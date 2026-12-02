// Benchmark: this B+ tree against std::map and (if available) SQLite.
//
//   bpt_bench [N]      default N = 500000
//
// Keys are 8 random bytes (big-endian u64, so byte order = numeric order),
// values 32 bytes. SQLite runs a WITHOUT ROWID table (itself a B-tree keyed by
// the primary key) with the journal and fsync turned off, inside one
// transaction, so neither side pays for durability: this compares the data
// structures, not crash safety.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "bpt/btree.hpp"
#ifdef BPT_HAVE_SQLITE
#include <sqlite3.h>
#endif

using namespace bpt;
using Clock = std::chrono::steady_clock;

static std::string key_of(std::uint64_t x) {
    std::string k(8, '\0');
    for (int i = 0; i < 8; i++) k[i] = char((x >> (56 - 8 * i)) & 0xFF);
    return k;
}

static double secs(Clock::time_point a) { return std::chrono::duration<double>(Clock::now() - a).count(); }

struct Row {
    std::string engine, phase;
    double seconds;
    std::size_t ops;
    std::string note;
};
static std::vector<Row> rows;

static void report(const std::string& engine, const std::string& phase, double s, std::size_t ops, std::string note = "") {
    rows.push_back({engine, phase, s, ops, note});
    std::printf("%-22s %-22s %8.3f s %12.0f ops/s  %s\n", engine.c_str(), phase.c_str(), s, ops / s, note.c_str());
    std::fflush(stdout);
}

int main(int argc, char** argv) {
    std::size_t n = argc > 1 ? std::stoul(argv[1]) : 500000;
    std::mt19937_64 rng(42);
    std::vector<std::uint64_t> ids(n);
    for (auto& x : ids) x = rng();
    std::vector<std::uint64_t> probes(n);
    for (std::size_t i = 0; i < n; i++) probes[i] = ids[rng() % n];
    const std::string value(32, 'v');
    const std::size_t ranges = 2000, per_range = 100;
    std::printf("N = %zu keys (8-byte keys, 32-byte values)\n\n", n);

    for (std::size_t pool : {256u, 65536u}) {
        std::string path = "bench_bpt.db";
        std::filesystem::remove(path);
        std::string name = "bpt pool " + std::to_string(pool * 4 / 1024) + " MiB";
        BTree t(path, {pool, true});
        auto t0 = Clock::now();
        for (auto x : ids) t.put(key_of(x), value);
        t.flush();
        auto& ps = t.pager().stats();
        report(name, "random insert", secs(t0), n,
               "disk writes " + std::to_string(ps.disk_writes) + ", reads " + std::to_string(ps.disk_reads));
        t.pager().reset_stats();
        t0 = Clock::now();
        std::size_t found = 0;
        for (auto x : probes) found += t.get(key_of(x)).has_value();
        report(name, "random lookup", secs(t0), n,
               "disk reads per lookup " + std::to_string(double(t.pager().stats().disk_reads) / double(n)).substr(0, 4));
        if (found != n) std::cerr << "lookup missed keys!\n";
        t0 = Clock::now();
        std::size_t seen = 0;
        for (std::size_t r = 0; r < ranges; r++) {
            std::size_t c = 0;
            t.scan(key_of(rng()), "", [&](std::string_view, std::string_view) { return ++c < per_range; });
            seen += c;
        }
        report(name, "range scan x100", secs(t0), seen);
        auto st = t.check();
        std::printf("%-22s height %u, %u pages, file %.1f MiB, leaf fill %.0f%%\n", name.c_str(), st.height, st.pages,
                    st.pages * 4096.0 / 1048576.0, st.leaf_fill * 100);
        std::filesystem::remove(path);
    }
    for (bool rightmost : {true, false}) {
        std::string path = "bench_seq.db";
        std::filesystem::remove(path);
        BTree t(path, {256, rightmost});
        auto t0 = Clock::now();
        for (std::uint64_t i = 0; i < n; i++) t.put(key_of(i), value);
        t.flush();
        auto st = t.check();
        report(rightmost ? "bpt, append split" : "bpt, even split", "sequential insert", secs(t0), n,
               "file " + std::to_string(st.pages * 4 / 1024) + " MiB, leaf fill " + std::to_string(int(st.leaf_fill * 100)) + "%");
        std::filesystem::remove(path);
    }
    {
        std::map<std::string, std::string> m;
        auto t0 = Clock::now();
        for (auto x : ids) m[key_of(x)] = value;
        report("std::map (memory)", "random insert", secs(t0), n);
        t0 = Clock::now();
        std::size_t found = 0;
        for (auto x : probes) found += m.count(key_of(x));
        report("std::map (memory)", "random lookup", secs(t0), n, found == n ? "" : "missed keys!");
        t0 = Clock::now();
        std::size_t seen = 0;
        for (std::size_t r = 0; r < ranges; r++) {
            auto it = m.lower_bound(key_of(rng()));
            for (std::size_t c = 0; c < per_range && it != m.end(); c++, ++it) seen++;
        }
        report("std::map (memory)", "range scan x100", secs(t0), seen);
    }
#ifdef BPT_HAVE_SQLITE
    for (int cache_mib : {1, 256}) {
        std::string sname = "SQLite (cache " + std::to_string(cache_mib) + " MiB)";
        std::string path = "bench_sqlite.db";
        std::filesystem::remove(path);
        sqlite3* db;
        sqlite3_open(path.c_str(), &db);
        std::string setup = "PRAGMA journal_mode=OFF; PRAGMA synchronous=OFF; PRAGMA cache_size=-" +
                            std::to_string(cache_mib * 1024) + "; CREATE TABLE kv(k BLOB PRIMARY KEY, v BLOB) WITHOUT ROWID;";
        sqlite3_exec(db, setup.c_str(), nullptr, nullptr, nullptr);
        sqlite3_stmt *ins, *sel, *rng_q;
        sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO kv VALUES(?, ?)", -1, &ins, nullptr);
        sqlite3_prepare_v2(db, "SELECT v FROM kv WHERE k = ?", -1, &sel, nullptr);
        sqlite3_prepare_v2(db, "SELECT k, v FROM kv WHERE k >= ? ORDER BY k LIMIT 100", -1, &rng_q, nullptr);
        auto t0 = Clock::now();
        sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr);
        for (auto x : ids) {
            auto k = key_of(x);
            sqlite3_bind_blob(ins, 1, k.data(), 8, SQLITE_TRANSIENT);
            sqlite3_bind_blob(ins, 2, value.data(), int(value.size()), SQLITE_STATIC);
            sqlite3_step(ins);
            sqlite3_reset(ins);
        }
        sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
        report(sname, "random insert", secs(t0), n);
        t0 = Clock::now();
        std::size_t found = 0;
        for (auto x : probes) {
            auto k = key_of(x);
            sqlite3_bind_blob(sel, 1, k.data(), 8, SQLITE_TRANSIENT);
            found += sqlite3_step(sel) == SQLITE_ROW;
            sqlite3_reset(sel);
        }
        report(sname, "random lookup", secs(t0), n);
        if (found != n) std::cerr << "sqlite lookup missed keys!\n";
        t0 = Clock::now();
        std::size_t seen = 0;
        for (std::size_t r = 0; r < ranges; r++) {
            auto k = key_of(rng());
            sqlite3_bind_blob(rng_q, 1, k.data(), 8, SQLITE_TRANSIENT);
            while (sqlite3_step(rng_q) == SQLITE_ROW) seen++;
            sqlite3_reset(rng_q);
        }
        report(sname, "range scan x100", secs(t0), seen);
        sqlite3_finalize(ins);
        sqlite3_finalize(sel);
        sqlite3_finalize(rng_q);
        sqlite3_close(db);
        std::printf("%-22s file %.1f MiB\n", sname.c_str(), std::filesystem::file_size(path) / 1048576.0);
        std::filesystem::remove(path);
    }
#endif
    return 0;
}
