#include "vfs/MvImageDecodeWorker.hpp"

#include <algorithm>
#include <utility>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace winter::vfs {

MvImageDecodeWorker::~MvImageDecodeWorker() { shutdown(); }

bool MvImageDecodeWorker::start(const RpgmvVfs* vfs, bool full_ram_mode,
                                std::size_t max_queue_size) {
    const std::size_t budget = full_ram_mode ? kFullRamCacheBytes : kAppletCacheBytes;
    return start_with_budget(vfs, budget, max_queue_size);
}

bool MvImageDecodeWorker::start_with_budget(const RpgmvVfs* vfs, std::size_t cache_budget_bytes,
                                            std::size_t max_queue_size) {
    shutdown();
    if (!vfs || !vfs->mounted()) return false;

    {
        std::lock_guard<std::mutex> lk(mutex_);
        vfs_ = vfs;
        cache_budget_bytes_ = std::max<std::size_t>(cache_budget_bytes, 64u * 1024u);
        max_queue_size_ = std::max<std::size_t>(max_queue_size, 8u);
        stop_requested_ = false;
        running_ = true;
        cache_bytes_ = 0u;
        lru_clock_ = 0u;
        completed_decode_count_ = 0u;
        dedup_hit_count_ = 0u;
    }

    worker_ = std::thread(&MvImageDecodeWorker::worker_loop, this);
    return true;
}

void MvImageDecodeWorker::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!running_ && !worker_.joinable()) {
            vfs_ = nullptr;
            urgent_queue_.clear();
            urgent_set_.clear();
            pending_queue_.clear();
            pending_set_.clear();
            in_flight_url_.clear();
            waiters_.clear();
            completed_.clear();
            cache_.clear();
            cache_bytes_ = 0u;
            return;
        }
        stop_requested_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard<std::mutex> lk(mutex_);
    running_ = false;
    stop_requested_ = false;
    vfs_ = nullptr;
    urgent_queue_.clear();
    urgent_set_.clear();
    pending_queue_.clear();
    pending_set_.clear();
    in_flight_url_.clear();
    waiters_.clear();
    completed_.clear();
    cache_.clear();
    cache_bytes_ = 0u;
}

bool MvImageDecodeWorker::is_running() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return running_;
}

std::shared_ptr<const RgbaImage> MvImageDecodeWorker::try_get_cached(std::string_view virtual_url) {
    if (virtual_url.empty()) return {};
    const std::string norm = RpgmvVfs::normalize_path(virtual_url);
    if (norm.empty()) return {};

    std::lock_guard<std::mutex> lk(mutex_);
    auto it = cache_.find(norm);
    if (it == cache_.end()) return {};
    it->second.last_use = ++lru_clock_;
    return it->second.image;
}

void MvImageDecodeWorker::put_cached(std::string_view virtual_url,
                                     std::shared_ptr<const RgbaImage> image) {
    if (virtual_url.empty() || !image || image->empty()) return;
    const std::string norm = RpgmvVfs::normalize_path(virtual_url);
    if (norm.empty()) return;

    std::lock_guard<std::mutex> lk(mutex_);
    store_cache_locked(norm, std::move(image));
}

void MvImageDecodeWorker::enqueue_prefetch(std::string_view virtual_url) {
    if (virtual_url.empty()) return;
    const std::string norm = RpgmvVfs::normalize_path(virtual_url);
    if (norm.empty()) return;

    bool should_notify = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!running_ || stop_requested_) return;
        if (cache_.find(norm) != cache_.end()) {
            ++dedup_hit_count_;
            return;
        }
        if (norm == in_flight_url_ || urgent_set_.find(norm) != urgent_set_.end() ||
            pending_set_.find(norm) != pending_set_.end()) {
            ++dedup_hit_count_;
            return;
        }
        if (pending_set_.size() >= max_queue_size_) {
            trim_queue_locked();
            if (pending_set_.size() >= max_queue_size_) return;
        }
        pending_set_.insert(norm);
        pending_queue_.push_back(norm);
        should_notify = true;
    }
    if (should_notify) cv_.notify_one();
}

bool MvImageDecodeWorker::enqueue_async(std::uint64_t request_id, std::string_view virtual_url,
                                        std::shared_ptr<const RgbaImage>& out_cached) {
    out_cached.reset();
    if (virtual_url.empty()) return false;
    const std::string norm = RpgmvVfs::normalize_path(virtual_url);
    if (norm.empty()) return false;

    bool should_notify = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto cit = cache_.find(norm);
        if (cit != cache_.end()) {
            cit->second.last_use = ++lru_clock_;
            out_cached = cit->second.image;
            ++dedup_hit_count_;
            return true;
        }
        if (!running_ || stop_requested_) {
            return false;
        }
        waiters_[norm].push_back(request_id);
        if (norm == in_flight_url_ || urgent_set_.find(norm) != urgent_set_.end()) {
            ++dedup_hit_count_;
            return false;
        }
        // Promote out of speculative prefetch set (O(1) lazy tombstone skip in pending_queue_)
        // so live async waiters immediately preempt speculative prefetches with zero double-decode.
        if (pending_set_.erase(norm) > 0u) {
            ++dedup_hit_count_;
        }
        urgent_set_.insert(norm);
        urgent_queue_.push_back(norm);
        should_notify = true;
    }
    if (should_notify) cv_.notify_one();
    return false;
}

void MvImageDecodeWorker::drain_completed(std::vector<CompletedDecode>& out) {
    out.clear();
    std::lock_guard<std::mutex> lk(mutex_);
    if (!completed_.empty()) {
        out.swap(completed_);
    }
}

std::size_t MvImageDecodeWorker::cache_bytes() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return cache_bytes_;
}

std::size_t MvImageDecodeWorker::cache_budget_bytes() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return cache_budget_bytes_;
}

std::size_t MvImageDecodeWorker::cached_count() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return cache_.size();
}

std::size_t MvImageDecodeWorker::pending_count() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return urgent_set_.size() + pending_set_.size();
}

std::uint64_t MvImageDecodeWorker::completed_decode_count() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return completed_decode_count_;
}

std::uint64_t MvImageDecodeWorker::dedup_hit_count() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return dedup_hit_count_;
}

void MvImageDecodeWorker::store_cache_locked(const std::string& norm_url,
                                             std::shared_ptr<const RgbaImage> img) {
    if (!img || img->empty()) return;
    const std::size_t bytes = img->rgba.size();
    if (bytes == 0u || bytes > cache_budget_bytes_) return;

    auto it = cache_.find(norm_url);
    if (it != cache_.end()) {
        if (cache_bytes_ >= it->second.bytes) cache_bytes_ -= it->second.bytes;
        else cache_bytes_ = 0u;
        it->second.image = std::move(img);
        it->second.bytes = bytes;
        it->second.last_use = ++lru_clock_;
        cache_bytes_ += bytes;
    } else {
        cache_.emplace(norm_url, CacheEntry{std::move(img), bytes, ++lru_clock_});
        cache_bytes_ += bytes;
    }
    evict_lru_locked();
}

void MvImageDecodeWorker::evict_lru_locked() {
    while (cache_bytes_ > cache_budget_bytes_ && !cache_.empty()) {
        auto victim = cache_.begin();
        for (auto it = cache_.begin(); it != cache_.end(); ++it) {
            if (it->second.last_use < victim->second.last_use) {
                victim = it;
            }
        }
        if (cache_bytes_ >= victim->second.bytes) cache_bytes_ -= victim->second.bytes;
        else cache_bytes_ = 0u;
        cache_.erase(victim);
    }
}

void MvImageDecodeWorker::trim_queue_locked() {
    // Discard any lazy-skipped tombstones first, then drop the oldest live speculative prefetch.
    while (!pending_queue_.empty()) {
        const std::string front = std::move(pending_queue_.front());
        pending_queue_.pop_front();
        if (pending_set_.erase(front) > 0u) {
            return;
        }
    }
}

void MvImageDecodeWorker::worker_loop() {
#ifdef __SWITCH__
    // Pin dedicated image decode worker to Core 1 (leaving Core 0 for QuickJS/Deko3D, Core 2 for Audren).
    (void)::svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, 1U << 1);
#endif

    for (;;) {
        std::string url;
        const RpgmvVfs* vfs = nullptr;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait(lk, [this] {
                return stop_requested_ || !urgent_queue_.empty() || !pending_queue_.empty();
            });
            if (stop_requested_) break;
            if (!urgent_queue_.empty()) {
                url = std::move(urgent_queue_.front());
                urgent_queue_.pop_front();
                urgent_set_.erase(url);
            } else {
                bool found = false;
                while (!pending_queue_.empty()) {
                    std::string cand = std::move(pending_queue_.front());
                    pending_queue_.pop_front();
                    if (pending_set_.erase(cand) > 0u) {
                        if (cache_.find(cand) != cache_.end()) {
                            continue;
                        }
                        url = std::move(cand);
                        found = true;
                        break;
                    }
                }
                if (!found) continue;
            }
            in_flight_url_ = url;
            vfs = vfs_;
        }

        // Decode off-lock on Core 1 using heap-allocated RgbaImage (tiny stack frame < 1024 B).
        auto decoded = std::make_shared<RgbaImage>();
        std::string derr;
        const bool ok = (vfs != nullptr) && load_image_from_vfs(*vfs, url, *decoded, derr);
        std::shared_ptr<const RgbaImage> const_img;
        if (ok && !decoded->empty()) {
            const_img = std::move(decoded);
        }

        {
            std::lock_guard<std::mutex> lk(mutex_);
            in_flight_url_.clear();
            if (stop_requested_) break;

            if (const_img) {
                store_cache_locked(url, const_img);
            }
            ++completed_decode_count_;

            auto wit = waiters_.find(url);
            if (wit != waiters_.end()) {
                for (std::uint64_t req_id : wit->second) {
                    completed_.push_back(
                        CompletedDecode{req_id, url, const_img, const_img != nullptr, derr});
                }
                waiters_.erase(wit);
            }
        }
    }
}

} // namespace winter::vfs
