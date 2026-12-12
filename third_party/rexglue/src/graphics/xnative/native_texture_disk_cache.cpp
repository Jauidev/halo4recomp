#include "native_texture_disk_cache.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#if !defined(_WIN32)
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <rex/logging.h>

#if !defined(_WIN32) && !defined(MADV_POPULATE_READ)
#define MADV_POPULATE_READ 22  // Linux 5.14 (older kernels answer EINVAL)
#endif

namespace rex::graphics::xnative {
namespace {

// H2 (rend41): the warm thread's queue bounds; a range beyond them is left to the recorder.
constexpr size_t kMaximumWarmRanges = 1024;
constexpr uint64_t kMaximumWarmBytes = 256ull << 20;

constexpr uint32_t kPackMagic = 0x50585447;    // "GTXP"
constexpr uint32_t kIndexMagic = 0x49585447;   // "GTXI"
constexpr uint32_t kRecordMagic = 0x52585447;  // "GTXR"
constexpr uint32_t kLayoutVersion = 1;

struct FileHeader {
  uint32_t magic;
  uint32_t layout;
  uint64_t version;
};
static_assert(sizeof(FileHeader) == 16);

struct RecordHeader {
  uint32_t magic;
  uint32_t size;
  uint64_t key_low;
  uint64_t key_high;
  uint64_t reserved;
};
static_assert(sizeof(RecordHeader) == 32);

struct IndexEntry {
  uint64_t key_low;
  uint64_t key_high;
  uint64_t offset;
  uint64_t size;
};
static_assert(sizeof(IndexEntry) == 32);

// Written records are published by one sync after this long, or once this many bytes wait.
constexpr uint64_t kSyncIntervalMs = 2000;
// Xcompiler (Halo 4, 2026-11-27): 4 MB (16 before): reads queued behind a 16 MB fdatasync came
// late and their textures were converted on the GPU again (frame spikes).
constexpr uint64_t kSyncBytes = 4ull << 20;
// Stores beyond this much queued data are dropped: the texture is stored when it comes back.
constexpr uint64_t kMaximumQueuedWriteBytes = 64ull << 20;
constexpr size_t kMaximumQueuedReads = 512;

uint64_t NowMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

#if !defined(_WIN32)
bool ReadExact(int fd, void* data, size_t size, uint64_t offset) {
  auto* bytes = static_cast<uint8_t*>(data);
  while (size) {
    const ssize_t done = pread(fd, bytes, size, off_t(offset));
    if (done < 0 && errno == EINTR) continue;
    if (done <= 0) return false;
    bytes += done;
    size -= size_t(done);
    offset += uint64_t(done);
  }
  return true;
}

bool WriteExact(int fd, const void* data, size_t size, uint64_t offset) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  while (size) {
    const ssize_t done = pwrite(fd, bytes, size, off_t(offset));
    if (done < 0 && errno == EINTR) continue;
    if (done <= 0) return false;
    bytes += done;
    size -= size_t(done);
    offset += uint64_t(done);
  }
  return true;
}

uint64_t FileSize(int fd) {
  struct stat status {};
  return fstat(fd, &status) == 0 ? uint64_t(status.st_size) : 0;
}

// The bytes were copied out (reads) or are on the storage (synced writes): the kernel need not
// keep them in the page cache. The phone runs short of memory in game (kswapd at 63 % of a core,
// 4 GB in swap; 2026-10-26), and the pack file reaches hundreds of MB.
void DropPageCache(int fd, uint64_t offset, uint64_t size) {
  posix_fadvise(fd, off_t(offset), off_t(size), POSIX_FADV_DONTNEED);
}
#endif

}  // namespace

std::unique_ptr<NativeTextureDiskCache> NativeTextureDiskCache::Open(const std::string& directory,
                                                                     uint64_t version,
                                                                     uint64_t byte_limit) {
#if defined(_WIN32)
  return nullptr;
#else
  std::unique_ptr<NativeTextureDiskCache> cache(new NativeTextureDiskCache());
  cache->byte_limit_ = byte_limit;
  if (!cache->Load(directory, version)) {
    return nullptr;
  }
  cache->thread_ = std::thread([self = cache.get()] { self->ThreadMain(); });
  if (cache->map_) {
    cache->warm_thread_ = std::thread([self = cache.get()] { self->WarmMain(); });
  }
  return cache;
#endif
}

bool NativeTextureDiskCache::Load(const std::string& directory, uint64_t version) {
#if defined(_WIN32)
  return false;
#else
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  pack_fd_ = open((directory + "/textures.pack").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  index_fd_ = open((directory + "/textures.index").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (pack_fd_ < 0 || index_fd_ < 0) {
    REXLOG_WARN("xport-texture-cache: cannot open {} ({}); textures are converted every time",
                directory, std::strerror(errno));
    return false;
  }
  const FileHeader pack_expected{kPackMagic, kLayoutVersion, version};
  const FileHeader index_expected{kIndexMagic, kLayoutVersion, version};
  FileHeader pack_header{};
  FileHeader index_header{};
  const bool valid = ReadExact(pack_fd_, &pack_header, sizeof(pack_header), 0) &&
                     ReadExact(index_fd_, &index_header, sizeof(index_header), 0) &&
                     !std::memcmp(&pack_header, &pack_expected, sizeof(FileHeader)) &&
                     !std::memcmp(&index_header, &index_expected, sizeof(FileHeader));
  pack_end_ = sizeof(FileHeader);
  index_end_ = sizeof(FileHeader);
  if (valid) {
    const uint64_t pack_size = FileSize(pack_fd_);
    std::vector<IndexEntry> index(size_t((FileSize(index_fd_) - sizeof(FileHeader)) /
                                         sizeof(IndexEntry)));
    if (!index.empty() && !ReadExact(index_fd_, index.data(), index.size() * sizeof(IndexEntry),
                                     sizeof(FileHeader))) {
      index.clear();
    }
    for (const IndexEntry& entry : index) {
      const uint64_t end = entry.offset + sizeof(RecordHeader) + entry.size;
      if (entry.offset < sizeof(FileHeader) || !entry.size || entry.size > UINT32_MAX ||
          end > pack_size) {
        break;
      }
      // A key stored again (its first record could not be read) takes its latest record.
      entries_[{entry.key_low, entry.key_high}] = {entry.offset, uint32_t(entry.size)};
      pack_end_ = std::max(pack_end_, end);
      index_end_ += sizeof(IndexEntry);
    }
    // Drops records written after the last sync (their entries were never written) and a
    // partly written index entry.
    if (ftruncate(pack_fd_, off_t(pack_end_)) || ftruncate(index_fd_, off_t(index_end_))) {
      REXLOG_WARN("xport-texture-cache: cannot trim {} ({})", directory, std::strerror(errno));
      return false;
    }
  } else if (ftruncate(pack_fd_, 0) || ftruncate(index_fd_, 0) ||
             !WriteExact(pack_fd_, &pack_expected, sizeof(FileHeader), 0) ||
             !WriteExact(index_fd_, &index_expected, sizeof(FileHeader), 0)) {
    REXLOG_WARN("xport-texture-cache: cannot create {} ({})", directory, std::strerror(errno));
    return false;
  }
  planned_pack_end_ = pack_end_;
  // Xcompiler (Halo 4, 2026-11-29): the whole byte limit is mapped once (address space only; the
  // file grows under it and only records wholly inside it are read). XNATIVE_TEXTURE_CACHE_MMAP=0
  // keeps the reads on the cache thread.
  const char* mmap_setting = std::getenv("XNATIVE_TEXTURE_CACHE_MMAP");
  if (!(mmap_setting && mmap_setting[0] == '0') && byte_limit_) {
    void* map = mmap(nullptr, size_t(byte_limit_), PROT_READ, MAP_SHARED, pack_fd_, 0);
    if (map != MAP_FAILED) {
      map_ = static_cast<const uint8_t*>(map);
      map_size_ = size_t(byte_limit_);
    } else {
      REXLOG_WARN("xport-texture-cache: cannot map the pack file ({}); reads stay on the cache "
                  "thread", std::strerror(errno));
    }
  }
  REXLOG_INFO("xport-texture-cache: {} textures, {} MB of {} MB in {}{}{}", entries_.size(),
              pack_end_ >> 20, byte_limit_ >> 20, directory, valid ? "" : " (new)",
              map_ ? ", read mapped" : "");
  return true;
#endif
}

NativeTextureDiskCache::~NativeTextureDiskCache() {
  {
    // The warm thread reads the mapping: joined before it is unmapped below.
    std::lock_guard lock(warm_mutex_);
    warm_stop_ = true;
    warm_ranges_.clear();
    warm_queued_bytes_ = 0;
  }
  warm_wake_.notify_all();
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
  read_finished_.notify_all();
#endif
  if (warm_thread_.joinable()) {
    warm_thread_.join();
  }
  {
    // Queued stores are dropped (they would delay shutdown); written ones are still published.
    std::lock_guard lock(mutex_);
    stop_ = true;
    for (const PendingWrite& write : writes_) pending_keys_.erase(write.key);
    writes_.clear();
  }
  wake_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
#if !defined(_WIN32)
  if (map_) munmap(const_cast<uint8_t*>(map_), map_size_);
  if (pack_fd_ >= 0) close(pack_fd_);
  if (index_fd_ >= 0) close(index_fd_);
#endif
}

std::shared_ptr<NativeTextureDiskCache::Read> NativeTextureDiskCache::Prefetch(const Key& key,
                                                                              size_t size,
                                                                              bool warm) {
  std::shared_ptr<Read> read;
  uint64_t offset = 0;
  {
    std::lock_guard lock(mutex_);
    const auto found = entries_.find(key);
    if (found == entries_.end() || found->second.size != size) {
      return nullptr;
    }
    const uint64_t end = found->second.offset + sizeof(RecordHeader) + found->second.size;
    if (map_ && end <= map_size_) {
      read = std::make_shared<Read>();
      read->mapped = map_ + found->second.offset;
      read->mapped_size = found->second.size;
      read->key = key;
      offset = found->second.offset;
      ++stats_.prefetches;
    } else {
      if (reads_.size() >= kMaximumQueuedReads) return nullptr;
      read = std::make_shared<Read>();
      reads_.push_back({key, found->second, read});
      ++stats_.prefetches;
      wake_.notify_one();
      return read;
    }
  }
#if !defined(_WIN32)
  // Outside the lock: the kernel starts reading the record's pages (all of them in parallel, not
  // behind this cache's writes) and returns.
  const uint64_t page = uint64_t(sysconf(_SC_PAGESIZE));
  const uint64_t first = offset & ~(page - 1);
  const uint64_t last = offset + sizeof(RecordHeader) + size;
  madvise(const_cast<uint8_t*>(map_) + first, size_t(last - first), MADV_WILLNEED);
  // H2 (rend41): WILLNEED only asks; the kernel may read part of a large record, or nothing under
  // memory pressure, and the recorder then waited (up to 12 ms a frame) and copied it through page
  // faults (66-108 ms frames coming back to an area). The warm thread reads the pages in now.
  if (warm) QueueWarm(first, last, *read);
#endif
  read->ready.store(true, std::memory_order_release);
  return read;
}

void NativeTextureDiskCache::QueueWarm(uint64_t first, uint64_t last, Read& read) {
  if (!map_ || last <= first) return;
  {
    std::lock_guard lock(warm_mutex_);
    if (warm_stop_ || !warm_thread_.joinable()) return;
    if (warm_ranges_.size() >= kMaximumWarmRanges ||
        warm_queued_bytes_ + (last - first) > kMaximumWarmBytes) {
      warm_dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    warm_ranges_.emplace_back(first, last);
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
    read.warm_ticket = ++warm_issued_;
#endif
    warm_queued_bytes_ += last - first;
  }
  warm_wake_.notify_one();
}

void NativeTextureDiskCache::WarmMain() {
#if !defined(_WIN32)
  // "XpTexCache" in the name: thread_policy.cpp keeps it on the little cores (nothing waits for it).
  pthread_setname_np(pthread_self(), "XpTexCacheWarm");
  const uint64_t page = uint64_t(sysconf(_SC_PAGESIZE));
  std::unique_lock lock(warm_mutex_);
  while (true) {
    warm_wake_.wait(lock, [this] { return warm_stop_ || !warm_ranges_.empty(); });
    if (warm_stop_) break;
    const uint64_t first = warm_ranges_.front().first;
    const uint64_t last = warm_ranges_.front().second;
    warm_ranges_.pop_front();
    warm_queued_bytes_ -= last - first;
    lock.unlock();
    const auto begin = std::chrono::steady_clock::now();
    // [first, last) lies in one published record, wholly inside the file: no page touched here
    // (nor the page MADV_POPULATE_READ rounds the end up to) is past its end.
    uint32_t mode = warm_mode_.load(std::memory_order_relaxed);
    bool warmed = false;
    if (mode != 2) {
      int result = -1;
      int error = 0;
      for (int attempt = 0; attempt < 4; ++attempt) {
        result = madvise(const_cast<uint8_t*>(map_) + first, size_t(last - first),
                         MADV_POPULATE_READ);
        error = result ? errno : 0;
        if (!result || (error != EINTR && error != EAGAIN)) break;
      }
      if (!result) {
        warmed = true;
        if (mode == 0) warm_mode_.store(mode = 1, std::memory_order_relaxed);
      } else if (error == EINVAL) {
        // A kernel before 5.14: a byte per page from now on.
        warm_mode_.store(mode = 2, std::memory_order_relaxed);
        REXLOG_INFO("xport-texture-cache: no MADV_POPULATE_READ; the warm thread reads a byte per "
                    "page");
      }
      // Any other error leaves the range to the recorder, as before.
    }
    if (mode == 2) {
      const volatile uint8_t* bytes = map_;
      for (uint64_t at = first; at < last; at += page) {
        (void)bytes[at];
      }
      warmed = true;
    }
    if (warmed) {
      const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::steady_clock::now() - begin)
                                       .count());
      warm_records_.fetch_add(1, std::memory_order_relaxed);
      warm_bytes_.fetch_add(last - first, std::memory_order_relaxed);
      warm_us_.fetch_add(us, std::memory_order_relaxed);
      uint64_t longest = warm_max_us_.load(std::memory_order_relaxed);
      while (us > longest &&
             !warm_max_us_.compare_exchange_weak(longest, us, std::memory_order_relaxed)) {
      }
    }
    lock.lock();
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
    ++warm_finished_;
    read_finished_.notify_all();
#endif
  }
#endif
}

#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
void NativeTextureDiskCache::WaitForRead(const Read& read,
                                         std::chrono::steady_clock::time_point deadline) {
  if (read.mapped && !read.warm_ticket) return;
  std::unique_lock lock(warm_mutex_);
  read_finished_.wait_until(lock, deadline, [&] {
    return warm_stop_ || (read.mapped ? warm_finished_ >= read.warm_ticket
                                     : read.ready.load(std::memory_order_acquire));
  });
}
#endif

bool NativeTextureDiskCache::Resident(const Read& read) const {
#if defined(_WIN32)
  return true;
#else
  if (!read.mapped) return read.ready.load(std::memory_order_acquire);
  const uintptr_t page = uintptr_t(sysconf(_SC_PAGESIZE));
  const uintptr_t first = uintptr_t(read.mapped) & ~(page - 1);
  const uintptr_t last = uintptr_t(read.mapped) + sizeof(RecordHeader) + read.mapped_size;
  const size_t pages = size_t((last - first + page - 1) / page);
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
  thread_local std::vector<unsigned char> resident;
  resident.resize(pages);
#else
  std::vector<unsigned char> resident(pages);
#endif
  if (mincore(reinterpret_cast<void*>(first), size_t(last - first), resident.data()) != 0) {
    return true;  // unknown: the copy faults in what is missing
  }
  for (unsigned char flags : resident) {
    if (!(flags & 1)) return false;
  }
  return true;
#endif
}

bool NativeTextureDiskCache::CopyMapped(const Read& read, void* out) {
  RecordHeader header{};
  std::memcpy(&header, read.mapped, sizeof(header));
  if (header.magic != kRecordMagic || header.size != read.mapped_size ||
      header.key_low != read.key.low || header.key_high != read.key.high) {
    std::lock_guard lock(mutex_);
    entries_.erase(read.key);  // the next store of the key appends a new record
    REXLOG_WARN("xport-texture-cache: mapped record of {:016X}{:016X} unreadable, dropped",
                read.key.high, read.key.low);
    return false;
  }
  std::memcpy(out, read.mapped + sizeof(header), read.mapped_size);
  std::lock_guard lock(mutex_);
  stats_.read_bytes += read.mapped_size;
  return true;
}

bool NativeTextureDiskCache::Contains(const Key& key, size_t size) {
  std::lock_guard lock(mutex_);
  if (pending_keys_.contains(key)) return true;
  const auto found = entries_.find(key);
  return found != entries_.end() && found->second.size == size;
}

bool NativeTextureDiskCache::WantsStore(const Key& key, size_t size) {
  std::lock_guard lock(mutex_);
  return !entries_.contains(key) && !pending_keys_.contains(key) &&
         queued_write_bytes_ + size <= kMaximumQueuedWriteBytes &&
         planned_pack_end_ + sizeof(RecordHeader) + size <= byte_limit_;
}

void NativeTextureDiskCache::Store(const Key& key, std::vector<uint8_t> data) {
  std::lock_guard lock(mutex_);
  const uint64_t record_size = sizeof(RecordHeader) + data.size();
  // The same texture converted twice before its first store was published is stored once.
  if (stop_ || data.empty() || data.size() > UINT32_MAX || entries_.contains(key) ||
      pending_keys_.contains(key) || queued_write_bytes_ + data.size() > kMaximumQueuedWriteBytes ||
      planned_pack_end_ + record_size > byte_limit_) {
    return;
  }
  pending_keys_.insert(key);
  queued_write_bytes_ += data.size();
  planned_pack_end_ += record_size;
  writes_.push_back({key, std::move(data)});
  wake_.notify_one();
}

NativeTextureDiskCache::Stats NativeTextureDiskCache::TakeStats() {
  std::lock_guard lock(mutex_);
  Stats stats = stats_;
  stats.records = entries_.size();
  stats.pack_bytes = planned_pack_end_;
  stats_ = {};
  stats.warmed = warm_records_.exchange(0, std::memory_order_relaxed);
  stats.warmed_bytes = warm_bytes_.exchange(0, std::memory_order_relaxed);
  stats.warm_us = warm_us_.exchange(0, std::memory_order_relaxed);
  stats.warm_max_us = warm_max_us_.exchange(0, std::memory_order_relaxed);
  stats.warm_dropped = warm_dropped_.exchange(0, std::memory_order_relaxed);
  stats.warm_mode = warm_mode_.load(std::memory_order_relaxed);
  return stats;
}

void NativeTextureDiskCache::ThreadMain() {
#if !defined(_WIN32)
  pthread_setname_np(pthread_self(), "XpTexCache");
#endif
  std::unique_lock lock(mutex_);
  while (true) {
    // Reads first: the recorder may be about to need them.
    if (!reads_.empty()) {
      PendingRead read = std::move(reads_.front());
      reads_.pop_front();
      lock.unlock();
      DoRead(read);
      lock.lock();
      continue;
    }
    const uint64_t now = NowMs();
    if (!unsynced_.empty() && (stop_ || unsynced_bytes_ >= kSyncBytes ||
                               now - first_unsynced_ms_ >= kSyncIntervalMs)) {
      lock.unlock();
      SyncAndPublish();
      lock.lock();
      continue;
    }
    if (!writes_.empty()) {
      PendingWrite write = std::move(writes_.front());
      writes_.pop_front();
      lock.unlock();
      DoWrite(write);
      lock.lock();
      queued_write_bytes_ -= write.data.size();
      continue;
    }
    if (stop_) {
      break;
    }
    if (unsynced_.empty()) {
      wake_.wait(lock);
    } else {
      wake_.wait_for(lock, std::chrono::milliseconds(kSyncIntervalMs - (now - first_unsynced_ms_)));
    }
  }
}

void NativeTextureDiskCache::DoRead(PendingRead& pending) {
#if !defined(_WIN32)
  RecordHeader header{};
  std::vector<uint8_t> data(pending.entry.size);
  const bool read = ReadExact(pack_fd_, &header, sizeof(header), pending.entry.offset) &&
                    header.magic == kRecordMagic && header.size == pending.entry.size &&
                    header.key_low == pending.key.low && header.key_high == pending.key.high &&
                    ReadExact(pack_fd_, data.data(), data.size(),
                              pending.entry.offset + sizeof(header));
  DropPageCache(pack_fd_, pending.entry.offset, sizeof(header) + pending.entry.size);
  {
    std::lock_guard lock(mutex_);
    if (read) {
      stats_.read_bytes += data.size();
    } else {
      // Not read again this session; the next store of the key appends a new record.
      entries_.erase(pending.key);
      REXLOG_WARN("xport-texture-cache: record at {} unreadable, dropped", pending.entry.offset);
    }
  }
  if (read) {
    pending.read->data = std::move(data);
  }
#endif
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
  {
    std::lock_guard lock(warm_mutex_);
    pending.read->ready.store(true, std::memory_order_release);
  }
  read_finished_.notify_all();
#else
  pending.read->ready.store(true, std::memory_order_release);
#endif
}

void NativeTextureDiskCache::DoWrite(PendingWrite& write) {
#if !defined(_WIN32)
  const RecordHeader header{kRecordMagic, uint32_t(write.data.size()), write.key.low,
                            write.key.high, 0};
  const uint64_t offset = pack_end_;
  if (!WriteExact(pack_fd_, &header, sizeof(header), offset) ||
      !WriteExact(pack_fd_, write.data.data(), write.data.size(), offset + sizeof(header))) {
    // Storage full or failing: stop storing; what is cached still loads.
    REXLOG_WARN("xport-texture-cache: write failed ({}); no more textures are stored",
                std::strerror(errno));
    std::lock_guard lock(mutex_);
    pending_keys_.erase(write.key);
    for (const PendingWrite& queued : writes_) {
      pending_keys_.erase(queued.key);
      queued_write_bytes_ -= queued.data.size();
    }
    writes_.clear();
    byte_limit_ = 0;
    return;
  }
  pack_end_ = offset + sizeof(header) + write.data.size();
  if (unsynced_.empty()) {
    first_unsynced_ms_ = NowMs();
  }
  unsynced_.push_back({write.key, {offset, uint32_t(write.data.size())}});
  unsynced_bytes_ += sizeof(header) + write.data.size();
#endif
}

void NativeTextureDiskCache::SyncAndPublish() {
#if !defined(_WIN32)
  // The records' bytes are on the storage before an index entry names them.
  bool published = fdatasync(pack_fd_) == 0;
  if (published) {
    const uint64_t first = unsynced_.front().second.offset;
    DropPageCache(pack_fd_, first, pack_end_ - first);
    std::vector<IndexEntry> index;
    index.reserve(unsynced_.size());
    for (const auto& [key, entry] : unsynced_) {
      index.push_back({key.low, key.high, entry.offset, entry.size});
    }
    published = WriteExact(index_fd_, index.data(), index.size() * sizeof(IndexEntry), index_end_);
    if (published) {
      index_end_ += index.size() * sizeof(IndexEntry);
    }
  }
  if (!published) {
    REXLOG_WARN("xport-texture-cache: sync failed ({}); {} textures not stored",
                std::strerror(errno), unsynced_.size());
  }
  std::lock_guard lock(mutex_);
  for (const auto& [key, entry] : unsynced_) {
    pending_keys_.erase(key);
    if (published) {
      entries_[key] = entry;
      ++stats_.stores;
      stats_.stored_bytes += entry.size;
    }
  }
#endif
  unsynced_.clear();
  unsynced_bytes_ = 0;
}

}  // namespace rex::graphics::xnative
