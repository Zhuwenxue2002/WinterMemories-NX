#pragma once

#include "mv/MvTypes.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace winter::mv {

// Persistent RPG Maker MV save store backed by crash-safe 4-step atomic writes
// (`.tmp -> fsync -> .bak -> rename`) + `.bak` auto-recovery + Switch `save:/` commit.
//
// Wave 11 B9 optimizations:
// - Bounded read-through LRU cache (32 entries / 8 MiB max, zero std::flat_*, zero static .bss)
//   so sai_Scenefile open/cursor navigation serves repeated slot checks/loads from RAM while
//   preserving `.bak` self-healing on cold disk reads.
// - Byte-identical write skip in save_item() to avoid redundant NAND churn and commits.
// - Optional single-frame deferred commit (`set_deferred_commit(true)` + `flush_pending_commit()`),
//   coalescing RPG Maker MV's 4-step slot overwrite (FileNbak -> FileN -> Global -> remove FileNbak)
//   from 4 fsdevCommitDevice("save") calls down to 1 while keeping every 4-step atomic write immediate.
//
// Canonical Web Storage key mapping (100% pure ASCII filenames):
//   "RPG Config"        -> config.rpgsave
//   "RPG Global"        -> global.rpgsave
//   "RPG File1".."16"   -> file1.rpgsave .. file16.rpgsave (sai_Scenefile 16-slot 2-col)
//   "RPG Common"        -> common.rpgsave       (UTA_CommonSave)
//   "Achievement: Game" -> achievements.rpgsave
// Direct lowercase `.rpgsave` names are also accepted; unknown keys are deterministically
// mapped to pure-ASCII `kv_<16hex>.rpgsave` so `nn::fs` never sees non-ASCII or path traversal.
class MvSaveStore final : public IMvSaveBackend {
public:
    static constexpr std::size_t kMaxCacheEntries = 32u;
    static constexpr std::size_t kMaxCacheBytes = 8u * 1024u * 1024u;

    explicit MvSaveStore(std::string save_dir);
    ~MvSaveStore() override;

    MvSaveStore(const MvSaveStore&) = delete;
    MvSaveStore& operator=(const MvSaveStore&) = delete;

    [[nodiscard]] const std::string& save_dir() const noexcept { return save_dir_; }
    void set_save_dir(std::string save_dir);
    void clear_cache() noexcept;

    // Deferred NAND commit control (default false so standalone callers commit immediately).
    // When enabled, save_item()/remove_item() still execute full 4-step atomic writes immediately,
    // mark commit_dirty_=true, and coalesce fsdevCommitDevice("save") into flush_pending_commit().
    void set_deferred_commit(bool enabled) noexcept;
    [[nodiscard]] bool deferred_commit() const noexcept { return deferred_commit_; }
    [[nodiscard]] bool has_pending_commit() const noexcept { return commit_dirty_; }
    bool flush_pending_commit() noexcept;

    bool save_item(std::string_view key, std::string_view value, std::string& err) override;
    bool load_item(std::string_view key, std::string& out_value) const override;
    bool has_item(std::string_view key) const override;
    bool remove_item(std::string_view key) override;

    // Diagnostics for unit tests & verification
    [[nodiscard]] std::size_t write_count() const noexcept { return write_count_; }
    [[nodiscard]] std::size_t recovery_count() const noexcept { return recovery_count_; }
    [[nodiscard]] std::size_t commit_count() const noexcept { return commit_count_; }
    [[nodiscard]] std::size_t disk_read_count() const noexcept { return disk_read_count_; }
    [[nodiscard]] std::size_t cache_hit_count() const noexcept { return cache_hit_count_; }
    [[nodiscard]] std::size_t unchanged_skip_count() const noexcept { return unchanged_skip_count_; }
    [[nodiscard]] std::size_t cache_entry_count() const noexcept { return cache_.size(); }
    [[nodiscard]] std::size_t cache_bytes() const noexcept { return cache_bytes_; }

    // Pure lexical helpers (exposed for unit tests)
    [[nodiscard]] static std::string key_to_filename(std::string_view key);
    [[nodiscard]] std::string resolve_path(std::string_view key) const;
    [[nodiscard]] static bool is_valid_save_payload(std::span<const std::uint8_t> raw) noexcept;

private:
    struct CacheEntry {
        std::string path;
        std::string value;
        bool exists = false;
        std::uint64_t last_use = 0u;
#ifndef __SWITCH__
        bool has_stat = false;
        std::uint64_t file_size = 0u;
        std::int64_t mtime_sec = 0;
        std::int64_t mtime_nsec = 0;
        std::uint64_t file_ino = 0u;
#endif
    };

    bool commit_now() const noexcept;
    void record_or_commit() const noexcept;
    CacheEntry* find_cache_entry(std::string_view path) const noexcept;
    void erase_cache_path(std::string_view path) const noexcept;
    void put_cache_entry(const std::string& path, std::string value, bool exists) const;
#ifndef __SWITCH__
    static void capture_host_stat(CacheEntry& entry) noexcept;
    static bool is_cache_entry_fresh_host(const CacheEntry& entry) noexcept;
#endif

    std::string save_dir_;
    bool deferred_commit_ = false;
    mutable bool commit_dirty_ = false;

    mutable std::vector<CacheEntry> cache_;
    mutable std::size_t cache_bytes_ = 0u;
    mutable std::uint64_t cache_clock_ = 0u;

    std::size_t write_count_ = 0u;
    std::size_t unchanged_skip_count_ = 0u;
    mutable std::size_t recovery_count_ = 0u;
    mutable std::size_t commit_count_ = 0u;
    mutable std::size_t disk_read_count_ = 0u;
    mutable std::size_t cache_hit_count_ = 0u;
};

} // namespace winter::mv
