#include "bpt/btree.hpp"

#include <algorithm>
#include <cstring>
#include <set>
#include <stdexcept>

namespace bpt {

namespace {

// Page header (all node and free pages):
//   0  u32 CRC-32 (filled in by the pager)   4  u8 type   6  u16 key count
//   8  u32 leaf: next leaf / internal: leftmost child / free: next free page
//  12  u32 leaf: previous leaf
// Entries follow at byte 16, packed in key order:
//   leaf      u16 key length, u16 value length, key, value
//   internal  u16 key length, u32 child, key     (child i+1, to the right of key i)
constexpr std::size_t HDR = 16;
constexpr std::size_t USABLE = PAGE_SIZE - HDR;
constexpr std::size_t MIN_FILL = USABLE / 4;
constexpr std::uint8_t LEAF = 1, INTERNAL = 2, FREE = 3, META = 4;
constexpr char MAGIC[8] = {'B', 'P', 'T', 'R', 'E', 'E', '\0', '\1'};

template <class T>
T get_at(const Page& p, std::size_t off) {
    T v;
    std::memcpy(&v, p.data() + off, sizeof v);
    return v;
}

template <class T>
void put_at(Page& p, std::size_t off, T v) {
    std::memcpy(p.data() + off, &v, sizeof v);
}

[[noreturn]] void corrupt(const std::string& why) { throw CorruptPage(why); }

}  // namespace

struct BTree::Node {
    bool leaf = true;
    std::vector<std::string> keys;
    std::vector<std::string> values;      // leaves
    std::vector<PageId> children;         // internal nodes: keys.size() + 1
    PageId next = 0, prev = 0;            // leaf chain; 0 means none (page 0 is the meta page)

    static std::size_t entry_size(bool leaf, const std::string& k, const std::string& v) {
        return leaf ? 4 + k.size() + v.size() : 6 + k.size();
    }

    std::size_t used() const {            // bytes used by entries
        std::size_t n = 0;
        for (std::size_t i = 0; i < keys.size(); i++) n += leaf ? 4 + keys[i].size() + values[i].size() : 6 + keys[i].size();
        return n;
    }
};

struct BTree::Split {
    std::string key;    // smallest key of the new right node (leaf), or the key moved up (internal)
    PageId right;
};

// ------------------------------------------------------------------ encoding

BTree::Node BTree::load(PageId id) {
    if (id == 0 || id >= pager_->page_count()) corrupt("child pointer " + std::to_string(id) + " out of range");
    Page p = pager_->read(id);
    Node n;
    std::uint8_t type = p[4];
    if (type != LEAF && type != INTERNAL) corrupt("page " + std::to_string(id) + " is not a tree node");
    n.leaf = type == LEAF;
    auto count = get_at<std::uint16_t>(p, 6);
    std::size_t off = HDR;
    auto need = [&](std::size_t bytes) {
        if (off + bytes > PAGE_SIZE) corrupt("entry runs past the end of page " + std::to_string(id));
    };
    if (n.leaf) {
        n.next = get_at<std::uint32_t>(p, 8);
        n.prev = get_at<std::uint32_t>(p, 12);
    } else {
        n.children.push_back(get_at<std::uint32_t>(p, 8));
    }
    for (std::size_t i = 0; i < count; i++) {
        if (n.leaf) {
            need(4);
            auto kl = get_at<std::uint16_t>(p, off), vl = get_at<std::uint16_t>(p, off + 2);
            off += 4;
            need(std::size_t(kl) + vl);
            n.keys.emplace_back(reinterpret_cast<const char*>(p.data() + off), kl);
            n.values.emplace_back(reinterpret_cast<const char*>(p.data() + off + kl), vl);
            off += kl + vl;
        } else {
            need(6);
            auto kl = get_at<std::uint16_t>(p, off);
            n.children.push_back(get_at<std::uint32_t>(p, off + 2));
            off += 6;
            need(kl);
            n.keys.emplace_back(reinterpret_cast<const char*>(p.data() + off), kl);
            off += kl;
        }
    }
    return n;
}

void BTree::store(PageId id, const Node& n) {
    if (n.used() > USABLE) throw std::logic_error("node does not fit in a page");
    Page p{};
    p[4] = n.leaf ? LEAF : INTERNAL;
    put_at<std::uint16_t>(p, 6, static_cast<std::uint16_t>(n.keys.size()));
    put_at<std::uint32_t>(p, 8, n.leaf ? n.next : n.children.at(0));
    put_at<std::uint32_t>(p, 12, n.leaf ? n.prev : 0);
    std::size_t off = HDR;
    for (std::size_t i = 0; i < n.keys.size(); i++) {
        const auto& k = n.keys[i];
        put_at<std::uint16_t>(p, off, static_cast<std::uint16_t>(k.size()));
        if (n.leaf) {
            const auto& v = n.values[i];
            put_at<std::uint16_t>(p, off + 2, static_cast<std::uint16_t>(v.size()));
            std::memcpy(p.data() + off + 4, k.data(), k.size());
            std::memcpy(p.data() + off + 4 + k.size(), v.data(), v.size());
            off += 4 + k.size() + v.size();
        } else {
            put_at<std::uint32_t>(p, off + 2, n.children[i + 1]);
            std::memcpy(p.data() + off + 6, k.data(), k.size());
            off += 6 + k.size();
        }
    }
    pager_->write(id, p);
}

// ------------------------------------------------------------------ meta and free list

BTree::BTree(const std::string& path, Options options)
    : pager_(std::make_unique<Pager>(path, options.pool_pages)), options_(options) {
    if (pager_->page_count() == 0) {
        pager_->extend();                         // page 0: meta
        root_ = pager_->extend();                 // page 1: an empty leaf
        height_ = 1;
        store(root_, Node{});
        save_meta();
        pager_->flush();
        return;
    }
    Page m = pager_->read(0);
    if (m[4] != META || std::memcmp(m.data() + 16, MAGIC, 8) != 0) corrupt("not a B+ tree file (bad meta page)");
    if (get_at<std::uint32_t>(m, 44) != PAGE_SIZE) corrupt("page size mismatch");
    root_ = get_at<std::uint32_t>(m, 24);
    height_ = get_at<std::uint32_t>(m, 28);
    count_ = get_at<std::uint64_t>(m, 32);
    free_head_ = get_at<std::uint32_t>(m, 40);
}

BTree::~BTree() {
    try {
        flush();
    } catch (...) {
        // destructors must not throw
    }
}

void BTree::save_meta() {
    Page m{};
    m[4] = META;
    std::memcpy(m.data() + 16, MAGIC, 8);
    put_at<std::uint32_t>(m, 24, root_);
    put_at<std::uint32_t>(m, 28, height_);
    put_at<std::uint64_t>(m, 32, count_);
    put_at<std::uint32_t>(m, 40, free_head_);
    put_at<std::uint32_t>(m, 44, static_cast<std::uint32_t>(PAGE_SIZE));
    pager_->write(0, m);
}

void BTree::flush() {
    save_meta();
    pager_->flush();
}

PageId BTree::allocate() {
    if (free_head_ == 0) return pager_->extend();
    PageId id = free_head_;
    Page p = pager_->read(id);
    if (p[4] != FREE) corrupt("free list points at a page in use");
    free_head_ = get_at<std::uint32_t>(p, 8);
    return id;
}

void BTree::release(PageId id) {
    Page p{};
    p[4] = FREE;
    put_at<std::uint32_t>(p, 8, free_head_);
    pager_->write(id, p);
    free_head_ = id;
}

// ------------------------------------------------------------------ lookup and scan

static std::size_t child_index(const BTree::Node& n, std::string_view key) {
    // keys >= keys[i] go right of separator i
    return static_cast<std::size_t>(std::upper_bound(n.keys.begin(), n.keys.end(), key,
                                                     [](std::string_view a, const std::string& b) { return a < b; }) -
                                    n.keys.begin());
}

// Lookups don't decode nodes into strings: they walk the packed entries of
// the page in place and compare bytes, which avoids an allocation per key.
static int compare(const std::uint8_t* a, std::size_t na, std::string_view b) {
    int c = std::memcmp(a, b.data(), std::min(na, b.size()));
    return c ? c : (na < b.size() ? -1 : na > b.size() ? 1 : 0);
}

std::optional<std::string> BTree::get(std::string_view key) {
    PageId id = root_;
    for (std::uint32_t level = 0;; level++) {
        if (level > height_ || id == 0 || id >= pager_->page_count()) corrupt("bad pointer during lookup");
        const Page& p = pager_->view(id);
        auto count = get_at<std::uint16_t>(p, 6);
        std::size_t off = HDR;
        if (p[4] == LEAF) {
            for (std::size_t i = 0; i < count; i++) {
                auto kl = get_at<std::uint16_t>(p, off), vl = get_at<std::uint16_t>(p, off + 2);
                if (off + 4 + kl + vl > PAGE_SIZE) corrupt("entry runs past the end of a page");
                int c = compare(p.data() + off + 4, kl, key);
                if (c == 0) return std::string(reinterpret_cast<const char*>(p.data() + off + 4 + kl), vl);
                if (c > 0) break;
                off += 4 + kl + vl;
            }
            return std::nullopt;
        }
        if (p[4] != INTERNAL) corrupt("page " + std::to_string(id) + " is not a tree node");
        PageId child = get_at<std::uint32_t>(p, 8);
        for (std::size_t i = 0; i < count; i++) {
            auto kl = get_at<std::uint16_t>(p, off);
            if (off + 6 + kl > PAGE_SIZE) corrupt("entry runs past the end of a page");
            if (compare(p.data() + off + 6, kl, key) > 0) break;     // separator > key: stay left of it
            child = get_at<std::uint32_t>(p, off + 2);
            off += 6 + kl;
        }
        id = child;
    }
}

void BTree::scan(std::string_view lo, std::string_view hi,
                 const std::function<bool(std::string_view, std::string_view)>& fn) {
    PageId id = root_;
    Node n = load(id);
    while (!n.leaf) n = load(n.children[child_index(n, lo)]);
    std::size_t i = std::lower_bound(n.keys.begin(), n.keys.end(), lo,
                                     [](const std::string& a, std::string_view b) { return a < b; }) - n.keys.begin();
    for (;;) {
        for (; i < n.keys.size(); i++) {
            if (!hi.empty() && n.keys[i] >= hi) return;
            if (!fn(n.keys[i], n.values[i])) return;
        }
        if (n.next == 0) return;
        n = load(n.next);
        i = 0;
    }
}

// ------------------------------------------------------------------ insertion

static void check_sizes(std::string_view key, std::string_view value) {
    if (key.empty() || key.size() > MAX_KEY) throw std::invalid_argument("key must be 1 to 255 bytes");
    if (value.size() > MAX_VALUE) throw std::invalid_argument("value must be at most 1024 bytes");
}

// Index at which to split an overfull node so both halves have about the same
// number of bytes; always leaves at least `min_left` entries on the left and one on the right.
static std::size_t byte_midpoint(const BTree::Node& n, std::size_t min_left) {
    std::size_t total = n.used(), acc = 0, i = 0;
    for (; i < n.keys.size(); i++) {
        std::size_t e = BTree::Node::entry_size(n.leaf, n.keys[i], n.leaf ? n.values[i] : std::string());
        if (acc + e / 2 >= total / 2) break;
        acc += e;
    }
    return std::clamp(i, min_left, n.keys.size() - 1);
}

// Stores node `n` (page `id`), splitting it first if it no longer fits.
// `before` is its size before this operation: a node that shrank below a
// quarter full reports `underfull` so its parent can rebalance it. A node
// that is small because it is the fresh right half of an append split is left
// alone. `append` = the change was an append at the right edge of the tree.
std::optional<BTree::Split> BTree::finish(PageId id, Node& n, std::size_t before, bool append, bool& underfull) {
    underfull = false;
    if (n.used() <= USABLE) {
        store(id, n);
        underfull = n.used() < before && n.used() < MIN_FILL;
        return std::nullopt;
    }
    // Overfull: split. An append at the right edge (sequential keys) splits off
    // just the newest entry, so the left node stays full.
    append = append && options_.rightmost_split;
    Node right;
    right.leaf = n.leaf;
    Split result;
    PageId rid = allocate();
    if (n.leaf) {
        counters_.leaf_splits++;
        counters_.append_splits += append;
        std::size_t s = append ? n.keys.size() - 1 : byte_midpoint(n, 1);
        right.keys.assign(n.keys.begin() + static_cast<std::ptrdiff_t>(s), n.keys.end());
        right.values.assign(n.values.begin() + static_cast<std::ptrdiff_t>(s), n.values.end());
        n.keys.resize(s);
        n.values.resize(s);
        right.next = n.next;
        right.prev = id;
        if (n.next) {
            Node after = load(n.next);
            after.prev = rid;
            store(n.next, after);
        }
        n.next = rid;
        result = {right.keys.front(), rid};
    } else {
        // keys[s] moves up; each side keeps at least one key.
        counters_.internal_splits++;
        counters_.append_splits += append;
        std::size_t s = append && n.keys.size() >= 3 ? n.keys.size() - 2 : byte_midpoint(n, 1);
        s = std::min(s, n.keys.size() - 2);
        result = {n.keys[s], rid};
        right.keys.assign(n.keys.begin() + static_cast<std::ptrdiff_t>(s) + 1, n.keys.end());
        right.children.assign(n.children.begin() + static_cast<std::ptrdiff_t>(s) + 1, n.children.end());
        n.keys.resize(s);
        n.children.resize(s + 1);
    }
    store(id, n);
    store(rid, right);
    return result;
}

// Applies a child's outcome to its parent `n`: rebalance an underfull child,
// insert the separator of a split one. Either can make `n` itself grow (a new
// separator may be longer than the old one) or shrink.
void BTree::absorb(Node& n, std::size_t idx, const std::optional<Split>& split, bool child_underfull) {
    if (child_underfull) rebalance(n, idx);
    if (split) {
        n.keys.insert(n.keys.begin() + static_cast<std::ptrdiff_t>(idx), split->key);
        n.children.insert(n.children.begin() + static_cast<std::ptrdiff_t>(idx) + 1, split->right);
    }
}

std::optional<BTree::Split> BTree::insert(PageId id, std::string_view key, std::string_view value, bool rightmost,
                                          bool& underfull) {
    Node n = load(id);
    const std::size_t before = n.used();
    if (n.leaf) {
        auto it = std::lower_bound(n.keys.begin(), n.keys.end(), key,
                                   [](const std::string& a, std::string_view b) { return a < b; });
        auto pos = static_cast<std::size_t>(it - n.keys.begin());
        if (it != n.keys.end() && *it == key) {
            n.values[pos] = std::string(value);
        } else {
            n.keys.insert(it, std::string(key));
            n.values.insert(n.values.begin() + static_cast<std::ptrdiff_t>(pos), std::string(value));
            count_++;
        }
        return finish(id, n, before, rightmost && pos == n.keys.size() - 1, underfull);
    }
    std::size_t idx = child_index(n, key);
    bool child_under = false;
    auto split = insert(n.children[idx], key, value, rightmost && idx == n.keys.size(), child_under);
    if (!split && !child_under) {
        underfull = false;
        return std::nullopt;                       // nothing changed at this level
    }
    bool append = rightmost && split && idx == n.keys.size();
    absorb(n, idx, split, child_under);
    return finish(id, n, before, append, underfull);
}

void BTree::grow_root(const Split& split) {
    Node root;
    root.leaf = false;
    root.keys.push_back(split.key);
    root.children = {root_, split.right};
    PageId id = allocate();
    store(id, root);
    root_ = id;
    height_++;
    counters_.root_grows++;
}

void BTree::put(std::string_view key, std::string_view value) {
    check_sizes(key, value);
    bool underfull = false;
    if (auto split = insert(root_, key, value, true, underfull)) grow_root(*split);
    shrink_root();   // a shorter value can trigger merges too
    save_meta();
}

// ------------------------------------------------------------------ deletion

// Fixes an underfull child `idx` of `parent` by merging it with a neighbour
// (if both fit in one page) or by redistributing their entries evenly.
// Changes `parent` in memory; the caller stores it.
void BTree::rebalance(Node& parent, std::size_t idx) {
    if (parent.children.size() < 2) return;
    std::size_t i = idx > 0 ? idx - 1 : idx;          // merge child i and i+1
    PageId aid = parent.children[i], bid = parent.children[i + 1];
    Node a = load(aid), b = load(bid);
    if (a.leaf) {
        if (a.used() + b.used() <= USABLE) {
            a.keys.insert(a.keys.end(), b.keys.begin(), b.keys.end());
            a.values.insert(a.values.end(), b.values.begin(), b.values.end());
            counters_.leaf_merges++;
            a.next = b.next;
            if (b.next) {
                Node after = load(b.next);
                after.prev = aid;
                store(b.next, after);
            }
            store(aid, a);
            release(bid);
            parent.keys.erase(parent.keys.begin() + static_cast<std::ptrdiff_t>(i));
            parent.children.erase(parent.children.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            return;
        }
        counters_.leaf_redistributions++;
        Node all;
        all.keys = a.keys;
        all.values = a.values;
        all.keys.insert(all.keys.end(), b.keys.begin(), b.keys.end());
        all.values.insert(all.values.end(), b.values.begin(), b.values.end());
        std::size_t s = byte_midpoint(all, 1);
        a.keys.assign(all.keys.begin(), all.keys.begin() + static_cast<std::ptrdiff_t>(s));
        a.values.assign(all.values.begin(), all.values.begin() + static_cast<std::ptrdiff_t>(s));
        b.keys.assign(all.keys.begin() + static_cast<std::ptrdiff_t>(s), all.keys.end());
        b.values.assign(all.values.begin() + static_cast<std::ptrdiff_t>(s), all.values.end());
        parent.keys[i] = b.keys.front();
    } else {
        Node all;
        all.leaf = false;
        all.keys = a.keys;
        all.keys.push_back(parent.keys[i]);           // the separator comes down
        all.keys.insert(all.keys.end(), b.keys.begin(), b.keys.end());
        all.children = a.children;
        all.children.insert(all.children.end(), b.children.begin(), b.children.end());
        if (all.used() <= USABLE) {
            counters_.internal_merges++;
            store(aid, all);
            release(bid);
            parent.keys.erase(parent.keys.begin() + static_cast<std::ptrdiff_t>(i));
            parent.children.erase(parent.children.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            return;
        }
        counters_.internal_redistributions++;
        std::size_t s = std::min(byte_midpoint(all, 1), all.keys.size() - 2);
        a.keys.assign(all.keys.begin(), all.keys.begin() + static_cast<std::ptrdiff_t>(s));
        a.children.assign(all.children.begin(), all.children.begin() + static_cast<std::ptrdiff_t>(s) + 1);
        parent.keys[i] = all.keys[s];                 // a new separator goes up
        b.keys.assign(all.keys.begin() + static_cast<std::ptrdiff_t>(s) + 1, all.keys.end());
        b.children.assign(all.children.begin() + static_cast<std::ptrdiff_t>(s) + 1, all.children.end());
    }
    store(aid, a);
    store(bid, b);
}

std::optional<BTree::Split> BTree::remove(PageId id, std::string_view key, bool& found, bool& underfull) {
    Node n = load(id);
    const std::size_t before = n.used();
    underfull = false;
    if (n.leaf) {
        auto it = std::lower_bound(n.keys.begin(), n.keys.end(), key,
                                   [](const std::string& a, std::string_view b) { return a < b; });
        if (it == n.keys.end() || *it != key) return std::nullopt;
        found = true;
        auto pos = it - n.keys.begin();
        n.keys.erase(it);
        n.values.erase(n.values.begin() + pos);
        count_--;
        return finish(id, n, before, false, underfull);
    }
    std::size_t idx = child_index(n, key);
    bool child_under = false;
    auto split = remove(n.children[idx], key, found, child_under);
    if (!split && !child_under) return std::nullopt;
    absorb(n, idx, split, child_under);
    return finish(id, n, before, false, underfull);   // a longer separator can even split this node
}

// An internal root left with a single child (after merges below it) is
// replaced by that child, and the tree gets one level shorter.
void BTree::shrink_root() {
    for (;;) {
        Node root = load(root_);
        if (root.leaf || !root.keys.empty()) return;
        PageId old = root_;
        root_ = root.children[0];
        release(old);
        height_--;
        counters_.root_shrinks++;
    }
}

bool BTree::erase(std::string_view key) {
    if (key.empty() || key.size() > MAX_KEY) return false;
    bool found = false, underfull = false;
    if (auto split = remove(root_, key, found, underfull)) grow_root(*split);
    shrink_root();
    if (found) save_meta();
    return found;
}

// ------------------------------------------------------------------ verification

TreeStats BTree::check() {
    TreeStats st;
    st.pages = pager_->page_count();
    std::vector<int> seen(st.pages, 0);
    seen[0] = 1;
    std::vector<PageId> leaves;
    std::uint64_t keys = 0, leaf_bytes = 0, internal_bytes = 0;
    auto fail = [](const std::string& why) { throw std::logic_error("invariant violated: " + why); };

    std::function<void(PageId, std::uint32_t, const std::string*, const std::string*, bool, bool)> walk =
        [&](PageId id, std::uint32_t depth, const std::string* lo, const std::string* hi, bool is_root, bool rightmost) {
            if (id == 0 || id >= st.pages) fail("pointer to page " + std::to_string(id));
            if (seen[id]++) fail("page " + std::to_string(id) + " reachable twice");
            Node n = load(id);
            if (n.used() > USABLE) fail("overfull page");
            for (std::size_t i = 0; i < n.keys.size(); i++) {
                if (i && !(n.keys[i - 1] < n.keys[i])) fail("keys out of order in page " + std::to_string(id));
                if (lo && n.keys[i] < *lo) fail("key below its lower bound in page " + std::to_string(id));
                if (hi && !(n.keys[i] < *hi)) fail("key at or above its upper bound in page " + std::to_string(id));
            }
            if (!is_root && !rightmost && n.used() < MIN_FILL)
                fail("page " + std::to_string(id) + " less than a quarter full");
            if (n.leaf) {
                if (depth + 1 != height_) fail("leaf at the wrong depth");
                leaves.push_back(id);
                keys += n.keys.size();
                leaf_bytes += n.used();
                st.leaves++;
                return;
            }
            if (n.keys.empty()) fail("internal page without keys");
            if (n.children.size() != n.keys.size() + 1) fail("child count");
            internal_bytes += n.used();
            st.internals++;
            for (std::size_t c = 0; c < n.children.size(); c++) {
                const std::string* clo = c == 0 ? lo : &n.keys[c - 1];
                const std::string* chi = c == n.keys.size() ? hi : &n.keys[c];
                walk(n.children[c], depth + 1, clo, chi, false, rightmost && c == n.keys.size());
            }
        };
    walk(root_, 0, nullptr, nullptr, true, true);

    // Leaf chain: same order as the tree walk, with matching back links.
    PageId prev = 0;
    for (std::size_t i = 0; i < leaves.size(); i++) {
        Node n = load(leaves[i]);
        if (n.prev != prev) fail("leaf back link");
        if (n.next != (i + 1 < leaves.size() ? leaves[i + 1] : 0)) fail("leaf chain");
        prev = leaves[i];
    }
    // Free list: free pages only, no cycles, and together with the tree it covers every page.
    for (PageId f = free_head_; f; ) {
        if (f >= st.pages || seen[f]++) fail("free list cycle or overlap at page " + std::to_string(f));
        Page p = pager_->read(f);
        if (p[4] != FREE) fail("free list page not marked free");
        st.free_pages++;
        f = get_at<std::uint32_t>(p, 8);
    }
    for (PageId p = 0; p < st.pages; p++)
        if (!seen[p]) fail("page " + std::to_string(p) + " leaked");
    if (keys != count_) fail("key count " + std::to_string(keys) + " != stored " + std::to_string(count_));
    st.keys = count_;
    st.height = height_;
    st.leaf_fill = st.leaves ? double(leaf_bytes) / (double(st.leaves) * USABLE) : 0;
    st.internal_fill = st.internals ? double(internal_bytes) / (double(st.internals) * USABLE) : 0;
    return st;
}

}  // namespace bpt
