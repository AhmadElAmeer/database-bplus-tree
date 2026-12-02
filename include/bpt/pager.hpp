// Page file with a buffer pool.
//
// The file is an array of PAGE_SIZE pages. Page 0 is the meta page (owned by
// the B+ tree); every page carries a CRC-32 of its contents in its first four
// bytes, written on every flush and checked on every read, so a corrupted or
// torn page is reported instead of being misread.
//
// Pages are read and written as whole copies (`read` / `write`); the pool
// keeps the most recently used `capacity` pages in memory and writes dirty
// pages back when they are evicted or on `flush()`.
#pragma once

#include <array>
#include <cstdint>
#include <list>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace bpt {

constexpr std::size_t PAGE_SIZE = 4096;
using PageId = std::uint32_t;
using Page = std::array<std::uint8_t, PAGE_SIZE>;

struct CorruptPage : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::uint32_t crc32(const std::uint8_t* data, std::size_t n);

struct PoolStats {
    std::uint64_t hits = 0, misses = 0, disk_reads = 0, disk_writes = 0;
};

class Pager {
public:
    // Opens (creating if needed) the file. capacity = pages kept in memory.
    Pager(const std::string& path, std::size_t capacity);
    ~Pager();
    Pager(const Pager&) = delete;
    Pager& operator=(const Pager&) = delete;

    Page read(PageId id);
    // A reference into the pool, valid only until the next call on this pager.
    const Page& view(PageId id);
    void write(PageId id, const Page& page);
    PageId page_count() const { return count_; }
    PageId extend();                 // appends a zeroed page, returns its id
    void flush();                    // writes back every dirty page and fsyncs
    void drop_cache();               // flush, then forget every cached page (for cold-cache measurements)
    const PoolStats& stats() const { return stats_; }
    void reset_stats() { stats_ = {}; }

private:
    struct Frame {
        PageId id;
        Page data;
        bool dirty;
        std::list<std::size_t>::iterator lru;
    };
    std::size_t frame_for(PageId id, bool load);
    void write_back(Frame& f);

    int fd_ = -1;
    std::size_t capacity_;
    PageId count_ = 0;
    std::vector<Frame> frames_;
    std::unordered_map<PageId, std::size_t> where_;
    std::list<std::size_t> lru_;      // front = most recently used
    PoolStats stats_;
};

}  // namespace bpt
