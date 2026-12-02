#include "bpt/pager.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace bpt {

std::uint32_t crc32(const std::uint8_t* data, std::size_t n) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; i++) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; i++) c = table[(c ^ data[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void fail(const std::string& what) {
    throw std::runtime_error(what + ": " + std::strerror(errno));
}

Pager::Pager(const std::string& path, std::size_t capacity) : capacity_(capacity < 4 ? 4 : capacity) {
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd_ < 0) fail("open " + path);
    struct stat st{};
    if (::fstat(fd_, &st) != 0) fail("stat " + path);
    if (st.st_size % static_cast<off_t>(PAGE_SIZE) != 0) {
        ::close(fd_);
        throw CorruptPage("file size is not a multiple of the page size");
    }
    count_ = static_cast<PageId>(st.st_size / static_cast<off_t>(PAGE_SIZE));
    frames_.reserve(capacity_);
}

Pager::~Pager() {
    try {
        flush();
    } catch (...) {
        // a destructor must not throw; callers who care call flush() themselves
    }
    if (fd_ >= 0) ::close(fd_);
}

void Pager::write_back(Frame& f) {
    if (!f.dirty) return;
    std::uint32_t c = crc32(f.data.data() + 4, PAGE_SIZE - 4);
    std::memcpy(f.data.data(), &c, 4);
    if (::pwrite(fd_, f.data.data(), PAGE_SIZE, static_cast<off_t>(f.id) * PAGE_SIZE) != static_cast<ssize_t>(PAGE_SIZE))
        fail("write page " + std::to_string(f.id));
    stats_.disk_writes++;
    f.dirty = false;
}

std::size_t Pager::frame_for(PageId id, bool load) {
    if (id >= count_) throw std::out_of_range("page " + std::to_string(id) + " beyond end of file");
    auto it = where_.find(id);
    if (it != where_.end()) {
        stats_.hits++;
        Frame& f = frames_[it->second];
        lru_.splice(lru_.begin(), lru_, f.lru);
        return it->second;
    }
    stats_.misses++;
    Page data{};
    if (load) {                                 // read and verify before touching the pool
        if (::pread(fd_, data.data(), PAGE_SIZE, static_cast<off_t>(id) * PAGE_SIZE) != static_cast<ssize_t>(PAGE_SIZE))
            fail("read page " + std::to_string(id));
        stats_.disk_reads++;
        std::uint32_t stored;
        std::memcpy(&stored, data.data(), 4);
        if (stored != crc32(data.data() + 4, PAGE_SIZE - 4))
            throw CorruptPage("checksum mismatch on page " + std::to_string(id));
    }
    std::size_t idx;
    if (frames_.size() < capacity_) {
        idx = frames_.size();
        frames_.push_back(Frame{id, {}, false, {}});
    } else {
        idx = lru_.back();                      // evict the least recently used page
        lru_.pop_back();
        write_back(frames_[idx]);
        where_.erase(frames_[idx].id);
        frames_[idx].id = id;
    }
    Frame& f = frames_[idx];
    f.data = data;
    f.dirty = false;
    lru_.push_front(idx);
    f.lru = lru_.begin();
    where_[id] = idx;
    return idx;
}

Page Pager::read(PageId id) {
    return frames_[frame_for(id, true)].data;
}

const Page& Pager::view(PageId id) {
    return frames_[frame_for(id, true)].data;
}

void Pager::write(PageId id, const Page& page) {
    Frame& f = frames_[frame_for(id, false)];  // the whole page is replaced: no need to read it
    f.data = page;
    f.dirty = true;
}

PageId Pager::extend() {
    PageId id = count_++;
    std::size_t idx = frame_for(id, false);    // a brand-new page needn't be read
    frames_[idx].data.fill(0);
    frames_[idx].dirty = true;
    return id;
}

void Pager::flush() {
    for (auto& f : frames_) write_back(f);
    if (fd_ >= 0 && ::fsync(fd_) != 0) fail("fsync");
}

void Pager::drop_cache() {
    flush();
    frames_.clear();
    where_.clear();
    lru_.clear();
}

}  // namespace bpt
