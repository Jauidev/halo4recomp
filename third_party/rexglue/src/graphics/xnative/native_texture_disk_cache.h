#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rex::graphics::xnative {

// DXT textures transcoded to ETC2 on the GPU (texture_detile_cs.glsl), kept in the
// phone's storage. The title streams the same textures in and out as the player moves, and each time a
// compute pass converted every block again; a texture converted once is now read back from the
// cache and uploaded as it is.
// Files in the cache directory:
//   textures.pack:  records appended one after another (RecordHeader, then the converted bytes);
//   textures.index: one IndexEntry per record, written only after its record's bytes are synced,
//                   so an entry never names bytes that a crash lost.
// Both start with a FileHeader whose version covers this layout and the conversion shader; any
// mismatch starts the cache over. One thread does all the file work: reads asked for when a texture
// is captured (Prefetch) are usually done before the recorder needs them (if not, the texture is
// converted on the GPU as before), and stores come from the recorder once the GPU has completed the
// frame that converted them.
class NativeTextureDiskCache {
 public:
  struct Key {
    uint64_t low = 0;
    uint64_t high = 0;
    bool operator==(const Key&) const = default;
    explicit operator bool() const { return low || high; }
  };

  // A record being read. data is complete once ready is set (release); it stays empty when the
  // record could not be read.
  struct Read {
    std::atomic<bool> ready{false};
    std::vector<uint8_t> data;
    // Xcompiler (Halo 4, 2026-11-29): with the pack file mapped, the record (its header, then
    // `mapped_size` converted bytes) in the mapping, ready at once: the kernel reads it in ahead
    // (MADV_WILLNEED) and the recorder copies it straight into its upload (CopyMapped). The one
    // cache thread read records one at a time behind its writes and syncs, and a 5.6 MB 2048x2048
    // DXN/DXT5 record missed the recorder's 12 ms wait nearly every time: converted again (100-200
    // ms GPU frames) though cached (rend28, xport-texkey reason=read-late).
    const uint8_t* mapped = nullptr;
    size_t mapped_size = 0;
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
    uint64_t warm_ticket = 0;  // 0 when no request was admitted
#endif
    Key key{};
  };

  // Null when the directory or its files cannot be used. byte_limit bounds the pack file.
  static std::unique_ptr<NativeTextureDiskCache> Open(const std::string& directory,
                                                      uint64_t version, uint64_t byte_limit);
  ~NativeTextureDiskCache();

  // Starts reading key's record when the cache has one of `size` bytes; null otherwise. warm (H2,
  // rend41): a mapped record is also queued to the warm thread, which brings its pages in.
  std::shared_ptr<Read> Prefetch(const Key& key, size_t size, bool warm = true);
  // Whether the cache has key's record of `size` bytes (stored or queued to be): a lookup in the
  // index in memory, no read is started.
  bool Contains(const Key& key, size_t size);
  // Whether storing `size` bytes for key would be kept: not cached or queued yet, room left.
  bool WantsStore(const Key& key, size_t size);
  void Store(const Key& key, std::vector<uint8_t> data);
  // A mapped read: whether all its pages are in memory now (mincore; does not block on the storage).
  bool Resident(const Read& read) const;
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
  void WaitForRead(const Read& read, std::chrono::steady_clock::time_point deadline);
#endif
  // A mapped read: checks its record header and copies its bytes to `out` (faulting in what is not
  // in memory yet). False, and the record dropped, when the header is not this key's.
  bool CopyMapped(const Read& read, void* out);

  // Counters since the last call (for the periodic log line).
  struct Stats {
    uint64_t prefetches = 0;
    uint64_t read_bytes = 0;
    uint64_t stores = 0;
    uint64_t stored_bytes = 0;
    uint64_t records = 0;
    uint64_t pack_bytes = 0;
    // H2 (rend41): mapped records brought into memory by the warm thread, their bytes, its time
    // (all, and the longest record), records not queued (queue full), and how it reads them
    // (0 none yet, 1 MADV_POPULATE_READ, 2 a byte per page).
    uint64_t warmed = 0;
    uint64_t warmed_bytes = 0;
    uint64_t warm_us = 0;
    uint64_t warm_max_us = 0;
    uint64_t warm_dropped = 0;
    uint32_t warm_mode = 0;
  };
  Stats TakeStats();

 private:
  struct KeyHash {
    size_t operator()(const Key& key) const { return size_t(key.low); }
  };
  struct Entry {
    uint64_t offset = 0;  // of the record header
    uint32_t size = 0;    // converted bytes after the header
  };
  struct PendingRead {
    Key key;
    Entry entry;
    std::shared_ptr<Read> read;
  };
  struct PendingWrite {
    Key key;
    std::vector<uint8_t> data;
  };

  NativeTextureDiskCache() = default;
  bool Load(const std::string& directory, uint64_t version);
  void ThreadMain();
  // H2 (rend41): the warm thread (XpTexCacheWarm, little cores): brings each prefetched mapped
  // record's pages into memory (MADV_WILLNEED only asks), so the recorder copies resident pages
  // instead of waiting for them or faulting them in.
  void WarmMain();
  void QueueWarm(uint64_t first, uint64_t last, Read& read);
  void DoRead(PendingRead& read);
  void DoWrite(PendingWrite& write);
  void SyncAndPublish();

  int pack_fd_ = -1;
  int index_fd_ = -1;
  uint64_t byte_limit_ = 0;
  // The pack file mapped read-only for its whole byte limit (the file grows under it; only
  // published records, wholly inside the file, are read). Null: reads go through the cache thread.
  const uint8_t* map_ = nullptr;
  size_t map_size_ = 0;

  std::mutex mutex_;
  std::condition_variable wake_;
  bool stop_ = false;
  // Records whose index entries are written (guarded by mutex_).
  std::unordered_map<Key, Entry, KeyHash> entries_;
  // Stores queued or written but not published yet (guarded by mutex_).
  std::unordered_set<Key, KeyHash> pending_keys_;
  std::deque<PendingRead> reads_;
  std::deque<PendingWrite> writes_;
  uint64_t queued_write_bytes_ = 0;
  // End of the pack file as the writes will leave it (guarded by mutex_).
  uint64_t planned_pack_end_ = 0;
  Stats stats_{};

  // Cache thread only (and Load): where the next record and index entry go, and records not
  // synced yet.
  uint64_t pack_end_ = 0;
  uint64_t index_end_ = 0;
  std::vector<std::pair<Key, Entry>> unsynced_;
  uint64_t unsynced_bytes_ = 0;
  uint64_t first_unsynced_ms_ = 0;

  std::thread thread_;

  // The warm thread's queue: byte ranges of the mapping [first, last), each inside one published
  // record (wholly inside the file: touching them never faults past its end). Guarded by
  // warm_mutex_; bounded, a full queue drops the range (the recorder faults it in as before).
  std::mutex warm_mutex_;
  std::condition_variable warm_wake_;
#if defined(__ANDROID__) && XPORT_TITLE_ID == 0x4D530919
  // The single warm worker completes admitted ranges in FIFO order.
  std::condition_variable read_finished_;
  uint64_t warm_issued_ = 0, warm_finished_ = 0;
#endif
  std::deque<std::pair<uint64_t, uint64_t>> warm_ranges_;
  uint64_t warm_queued_bytes_ = 0;
  bool warm_stop_ = false;
  std::atomic<uint64_t> warm_records_{0}, warm_bytes_{0}, warm_us_{0}, warm_max_us_{0},
      warm_dropped_{0};
  std::atomic<uint32_t> warm_mode_{0};
  std::thread warm_thread_;
};

}  // namespace rex::graphics::xnative
