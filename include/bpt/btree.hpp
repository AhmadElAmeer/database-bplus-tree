// A disk-resident B+ tree mapping byte-string keys to byte-string values.
//
// Layout: page 0 is the meta page (magic, root, height, key count, free list).
// Leaves hold sorted (key, value) pairs and are chained left to right for range
// scans; internal nodes hold separator keys and child page numbers. Keys
// compare bytewise (like memcmp, shorter first on a common prefix).
//
// Invariants (checked by `check()`):
//   * every leaf is at the same depth;
//   * keys are strictly increasing within a node, and every key in child i of
//     an internal node lies in [separator i, separator i+1);
//   * the leaf chain visits every leaf in key order, with matching back links;
//   * every page is reachable exactly once, or is on the free list;
//   * every node except the root and nodes on the rightmost path is at least
//     a quarter full (by bytes). The rightmost path is exempt because of the
//     sequential-insert optimisation, which leaves a nearly empty node there.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "bpt/pager.hpp"

namespace bpt {

constexpr std::size_t MAX_KEY = 255;
constexpr std::size_t MAX_VALUE = 1024;

struct Options {
    std::size_t pool_pages = 256;   // buffer pool size (pages of 4 KiB)
    bool rightmost_split = true;    // split appends at the right edge unevenly (see README)
};

struct TreeStats {
    std::uint64_t keys = 0;
    std::uint32_t height = 0;       // 1 = the root is a leaf
    std::uint32_t pages = 0;        // pages in the file, including meta and free pages
    std::uint32_t free_pages = 0;
    std::uint32_t leaves = 0, internals = 0;
    double leaf_fill = 0, internal_fill = 0;   // average bytes used / usable bytes
};

// How often each structural operation happened (since the tree was opened).
struct Counters {
    std::uint64_t leaf_splits = 0, internal_splits = 0, append_splits = 0;
    std::uint64_t leaf_merges = 0, internal_merges = 0, leaf_redistributions = 0, internal_redistributions = 0;
    std::uint64_t root_grows = 0, root_shrinks = 0;
};

class BTree {
public:
    BTree(const std::string& path, Options options = {});
    ~BTree();
    BTree(const BTree&) = delete;
    BTree& operator=(const BTree&) = delete;

    std::optional<std::string> get(std::string_view key);
    void put(std::string_view key, std::string_view value);   // inserts or replaces
    bool erase(std::string_view key);                          // false if absent

    // Calls fn(key, value) for keys in [lo, hi) in order; an empty hi means
    // "to the end". fn returns false to stop early.
    void scan(std::string_view lo, std::string_view hi,
              const std::function<bool(std::string_view, std::string_view)>& fn);

    std::uint64_t size() const { return count_; }
    void flush();                     // writes everything to disk and fsyncs
    TreeStats check();                // verifies every invariant (throws on violation) and measures
    Pager& pager() { return *pager_; }
    const Counters& counters() const { return counters_; }

    struct Node;                      // defined in btree.cpp

private:
    Node load(PageId id);
    void store(PageId id, const Node& n);
    PageId allocate();
    void release(PageId id);
    void save_meta();

    struct Split;
    std::optional<Split> insert(PageId id, std::string_view key, std::string_view value, bool rightmost, bool& underfull);
    std::optional<Split> remove(PageId id, std::string_view key, bool& found, bool& underfull);
    std::optional<Split> finish(PageId id, Node& n, std::size_t before, bool append, bool& underfull);
    void absorb(Node& n, std::size_t idx, const std::optional<Split>& split, bool child_underfull);
    void rebalance(Node& parent, std::size_t idx);
    void grow_root(const Split& split);
    void shrink_root();

    std::unique_ptr<Pager> pager_;
    Options options_;
    PageId root_ = 0;
    std::uint32_t height_ = 0;
    std::uint64_t count_ = 0;
    PageId free_head_ = 0;
    Counters counters_;
};

}  // namespace bpt
