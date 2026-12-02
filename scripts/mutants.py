"""Plant one bug at a time, rebuild, and check that the tests catch it.

    python3 scripts/mutants.py [--only TEXT] [--full]

Uses a separate build directory (build-mutants). By default the unit tests
run with --quick (fewer random operations) to keep this fast; --full runs
them at normal size. Every pattern must occur exactly once.
"""

import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
B, P = "src/btree.cpp", "src/pager.cpp"

MUTANTS = [
    (B, "if (compare(p.data() + off + 6, kl, key) > 0) break;", "if (compare(p.data() + off + 6, kl, key) >= 0) break;",
     "lookup sends a key equal to a separator left"),
    (B, "[](std::string_view a, const std::string& b) { return a < b; })", "[](std::string_view a, const std::string& b) { return a <= b; })",
     "insert/delete descend on the wrong side of an equal separator"),
    (B, "                if (c > 0) break;\n", "                if (c < 0) break;\n", "leaf lookup stops too early"),
    (B, "    return c ? c : (na < b.size() ? -1 : na > b.size() ? 1 : 0);", "    return c ? c : (na < b.size() ? 1 : na > b.size() ? -1 : 0);",
     "shorter key sorts after its extension"),
    (B, "            after.prev = rid;\n            store(n.next, after);", "            store(n.next, after);", "split forgets the back link"),
    (B, "        n.next = rid;\n        result = {right.keys.front(), rid};", "        result = {right.keys.front(), rid};", "split forgets the forward link"),
    (B, "    append = append && options_.rightmost_split;", "    append = options_.rightmost_split;", "every split is an append split"),
    (B, "        underfull = n.used() < before && n.used() < MIN_FILL;\n        return std::nullopt;\n    }\n    // Overfull",
     "        underfull = (n.used() < before || n.used() > 0) && n.used() < MIN_FILL;\n        return std::nullopt;\n    }\n    // Overfull", "fresh append halves get rebalanced"),
    (B, "            store(aid, a);\n            release(bid);\n            parent.keys.erase", "            store(aid, a);\n            parent.keys.erase",
     "leaf merge leaks the page"),
    (B, "                after.prev = aid;\n", "", "leaf merge forgets the back link"),
    (B, "        parent.keys[i] = b.keys.front();", "", "leaf redistribution keeps a stale separator"),
    (B, "        parent.keys[i] = all.keys[s];                 // a new separator goes up",
     "        parent.keys[i] = all.keys[s + 1];", "internal redistribution picks the wrong separator"),
    (B, "    if (auto split = remove(root_, key, found, underfull)) grow_root(*split);\n    shrink_root();",
     "    if (auto split = remove(root_, key, found, underfull)) grow_root(*split);", "root never shrinks"),
    (B, "        count_--;\n", "", "delete doesn't update the key count"),
    (B, "            n.values[pos] = std::string(value);\n", "            n.values[pos] = std::string(value);\n            count_++;\n",
     "replacing a value counts a new key"),
    (B, "    if (free_head_ == 0) return pager_->extend();", "    return pager_->extend();", "free pages never reused"),
    (B, "    put_at<std::uint32_t>(p, 8, free_head_);\n    pager_->write(id, p);", "    pager_->write(id, p);", "free list loses its tail"),
    (B, "            if (!hi.empty() && n.keys[i] >= hi) return;", "            if (!hi.empty() && n.keys[i] > hi) return;", "scan includes the upper bound"),
    (B, "    put_at<std::uint64_t>(m, 32, count_);\n", "", "key count not persisted"),
    (B, "        n.children.push_back(get_at<std::uint32_t>(p, 8));", "        n.children.push_back(get_at<std::uint32_t>(p, 12));",
     "leftmost child read from the wrong offset"),
    (B, "        std::size_t s = append ? n.keys.size() - 1 : byte_midpoint(n, 1);", "        std::size_t s = append ? n.keys.size() - 1 : n.keys.size() / 2;",
     "leaf split by count, not bytes"),
    (B, "        if (acc + e / 2 >= total / 2) break;", "        if (acc >= total) break;", "split point at the end"),
    (P, "        if (stored != crc32(data.data() + 4, PAGE_SIZE - 4))\n            throw", "        if (false)\n            throw",
     "checksums not verified"),
    (P, "        lru_.pop_back();\n        write_back(frames_[idx]);", "        lru_.pop_back();", "evicted dirty pages are lost"),
    (P, "    for (auto& f : frames_) write_back(f);", "", "flush writes nothing"),
    (P, "    if (st.st_size % static_cast<off_t>(PAGE_SIZE) != 0) {", "    if (false) {", "misaligned files accepted"),
]


def run(cmd, timeout):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, timeout=timeout)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only")
    ap.add_argument("--full", action="store_true")
    a = ap.parse_args()
    for f, old, new, why in MUTANTS:
        n = (ROOT / f).read_text().count(old)
        if n != 1:
            sys.exit(f"pattern for '{why}' occurs {n} times in {f}")
    build = ROOT / "build-mutants"
    run(["cmake", "-S", ".", "-B", str(build), "-DCMAKE_BUILD_TYPE=Release"], 600)
    test = [str(build / "bpt_tests")] + ([] if a.full else ["--quick"])
    chosen = [m for m in MUTANTS if not a.only or a.only in m[3]]
    caught = 0
    for f, old, new, why in chosen:
        path = ROOT / f
        orig = path.read_text()
        path.write_text(orig.replace(old, new))
        try:
            b = run(["cmake", "--build", str(build), "-j2", "--target", "bpt_tests"], 900)
            if b.returncode != 0:
                ok, how = True, " (does not compile)"
            else:
                r = run(test, 600)
                ok, how = r.returncode != 0, ""
        except subprocess.TimeoutExpired:
            ok, how = True, " (time limit)"
        finally:
            path.write_text(orig)
        caught += ok
        print(f"{'caught  ' if ok else 'MISSED  '} {why}{how}", flush=True)
    run(["cmake", "--build", str(build), "-j2", "--target", "bpt_tests"], 900)   # restore the binary
    print(f"\n{caught}/{len(chosen)} planted bugs caught")
    sys.exit(0 if caught == len(chosen) else 1)


if __name__ == "__main__":
    main()
