#pragma once

#include "vfs/MvImageDecoder.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace winter::vfs {

// Dedicated single-thread background image decode worker (pinned to Core 1 on Nintendo Switch).
// Offloads encrypted `.rpgmvp` / `.png` decoding for multi-frame `PictureAnimation` /
// `Nupu_AnimeSetter` sequences off Core 0 while maintaining a bounded decoded RGBA LRU cache.
//
// Threading & lifetime contract:
//   - Core 0 calls `start()`, `try_get_cached()`, `put_cached()`, `enqueue_prefetch()`,
//     `enqueue_async()`, `drain_completed()`, and `shutdown()`.
//   - Core 1 worker reads only from the mounted immutable `RpgmvVfs`.
//   - `shutdown()` deterministically joins the worker thread BEFORE `vfs` is destroyed/unmounted.
class MvImageDecodeWorker {
public:
    static constexpr std::size_t kFullRamCacheBytes = 512u * 1024u * 1024u;
    static constexpr std::size_t kAppletCacheBytes = 24u * 1024u * 1024u;
    static constexpr std::size_t kDefaultMaxQueueSize = 1024u;

    struct CompletedDecode {
        std::uint64_t request_id = 0u;
        std::string normalized_url;
        std::shared_ptr<const RgbaImage> image;
        bool ok = false;
        std::string error;
    };

    MvImageDecodeWorker() = default;
    ~MvImageDecodeWorker();

    MvImageDecodeWorker(const MvImageDecodeWorker&) = delete;
    MvImageDecodeWorker& operator=(const MvImageDecodeWorker&) = delete;

    // Starts the dedicated worker thread with the memory budget for Full-RAM (512 MiB) or Applet (24 MiB).
    bool start(const RpgmvVfs* vfs, bool full_ram_mode,
               std::size_t max_queue_size = kDefaultMaxQueueSize);
    // Custom byte budget overload (primarily for unit tests).
    bool start_with_budget(const RpgmvVfs* vfs, std::size_t cache_budget_bytes,
                           std::size_t max_queue_size = kDefaultMaxQueueSize);

    // Stops and joins the dedicated worker thread deterministically and clears all queues/cache.
    void shutdown();

    [[nodiscard]] bool is_running() const noexcept;

    // Lock-guarded O(1) lookup in the decoded RGBA LRU cache (touches LRU timestamp on hit).
    [[nodiscard]] std::shared_ptr<const RgbaImage> try_get_cached(std::string_view virtual_url);

    // Inserts an already-decoded image (e.g. frame 0 synchronous decode) into the LRU cache.
    void put_cached(std::string_view virtual_url, std::shared_ptr<const RgbaImage> image);

    // Queues a background prefetch for `virtual_url` (no completion notification).
    // Deduplicates against ready cache, queued URLs, and the currently decoding URL.
    void enqueue_prefetch(std::string_view virtual_url);

    // Requests an asynchronous decode for `virtual_url` associated with `request_id`.
    // Returns true and writes `out_cached` immediately if already present in the ready LRU cache;
    // otherwise queues/attaches to the Core 1 decode job and returns false (completion delivered
    // via `drain_completed`).
    [[nodiscard]] bool enqueue_async(std::uint64_t request_id, std::string_view virtual_url,
                                     std::shared_ptr<const RgbaImage>& out_cached);

    // Non-blocking Core 0 drain of completed async decode requests.
    void drain_completed(std::vector<CompletedDecode>& out);

    // Diagnostic counters (thread-safe).
    [[nodiscard]] std::size_t cache_bytes() const noexcept;
    [[nodiscard]] std::size_t cache_budget_bytes() const noexcept;
    [[nodiscard]] std::size_t cached_count() const noexcept;
    [[nodiscard]] std::size_t pending_count() const noexcept;
    [[nodiscard]] std::uint64_t completed_decode_count() const noexcept;
    [[nodiscard]] std::uint64_t dedup_hit_count() const noexcept;

private:
    struct CacheEntry {
        std::shared_ptr<const RgbaImage> image;
        std::size_t bytes = 0u;
        std::uint64_t last_use = 0u;
    };

    void worker_loop();
    void store_cache_locked(const std::string& norm_url, std::shared_ptr<const RgbaImage> img);
    void evict_lru_locked();
    void trim_queue_locked();

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;

    const RpgmvVfs* vfs_ = nullptr;
    bool running_ = false;
    bool stop_requested_ = false;
    std::size_t cache_budget_bytes_ = kFullRamCacheBytes;
    std::size_t max_queue_size_ = kDefaultMaxQueueSize;

    std::deque<std::string> urgent_queue_;
    std::unordered_set<std::string> urgent_set_;
    std::deque<std::string> pending_queue_;
    std::unordered_set<std::string> pending_set_;
    std::string in_flight_url_;
    std::unordered_map<std::string, std::vector<std::uint64_t>> waiters_;
    std::vector<CompletedDecode> completed_;

    std::unordered_map<std::string, CacheEntry> cache_;
    std::size_t cache_bytes_ = 0u;
    std::uint64_t lru_clock_ = 0u;

    std::uint64_t completed_decode_count_ = 0u;
    std::uint64_t dedup_hit_count_ = 0u;
};

} // namespace winter::vfs
