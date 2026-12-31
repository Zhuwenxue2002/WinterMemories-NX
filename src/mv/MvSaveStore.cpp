#include "mv/MvSaveStore.hpp"

#include "core/AtomicFile.hpp"
#include "core/Log.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sys/stat.h>
#include <system_error>
#include <utility>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace winter::mv {

namespace {

inline char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool parse_positive_digits(std::string_view s, int& out) noexcept {
    if (s.empty() || s.size() > 6u) return false;
    int v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    if (v <= 0) return false;
    out = v;
    return true;
}

bool is_safe_ascii_rpgsave(std::string_view s) noexcept {
    constexpr std::string_view kExt = ".rpgsave";
    if (s.size() <= kExt.size() || s.size() > 64u) return false;
    if (s.substr(s.size() - kExt.size()) != kExt) return false;
    const std::string_view stem = s.substr(0u, s.size() - kExt.size());
    for (char c : stem) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

std::uint64_t fnv1a_64(std::string_view s) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<std::uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

#ifdef __SWITCH__
bool starts_with_save_device(std::string_view path) noexcept {
    return path.size() >= 5u &&
           ascii_lower(path[0]) == 's' &&
           ascii_lower(path[1]) == 'a' &&
           ascii_lower(path[2]) == 'v' &&
           ascii_lower(path[3]) == 'e' &&
           path[4] == ':';
}
#endif

std::string normalize_save_dir(std::string_view raw) {
    std::string out = winter::normalize_fs_path(raw);
    while (out.size() > 1u && out.back() == '/' && out[out.size() - 2u] != ':') {
        out.pop_back();
    }
    return out;
}

bool stat_regular_file_size(const std::string& path, std::uint64_t& out_size) noexcept {
    out_size = 0u;
    if (path.empty()) return false;
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        return false;
    }
    out_size = static_cast<std::uint64_t>(st.st_size);
    return true;
}

bool read_exact_file_bytes(const std::string& path, std::size_t expected_size,
                           std::string& out) {
    out.clear();
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    out.resize(expected_size);
    if (expected_size > 0u) {
        const std::size_t got = std::fread(out.data(), 1u, expected_size, fp);
        const int err = std::ferror(fp);
        (void)std::fclose(fp);
        if (err != 0 || got != expected_size) {
            out.clear();
            return false;
        }
        return true;
    }
    (void)std::fclose(fp);
    return true;
}

} // namespace

MvSaveStore::MvSaveStore(std::string save_dir) : save_dir_(normalize_save_dir(save_dir)) {}

MvSaveStore::~MvSaveStore() {
    if (commit_dirty_) {
        (void)flush_pending_commit();
    }
}

void MvSaveStore::set_save_dir(std::string save_dir) {
    const std::string next = normalize_save_dir(save_dir);
    if (next == save_dir_) return;
    if (commit_dirty_) {
        (void)flush_pending_commit();
    }
    clear_cache();
    save_dir_ = next;
}

void MvSaveStore::clear_cache() noexcept {
    cache_.clear();
    cache_bytes_ = 0u;
    cache_clock_ = 0u;
}

void MvSaveStore::set_deferred_commit(bool enabled) noexcept {
    deferred_commit_ = enabled;
    if (!deferred_commit_ && commit_dirty_) {
        (void)flush_pending_commit();
    }
}

bool MvSaveStore::flush_pending_commit() noexcept {
    if (!commit_dirty_) {
        return false;
    }
    const bool ok = commit_now();
    if (ok) {
        commit_dirty_ = false;
    }
    return ok;
}

std::string MvSaveStore::key_to_filename(std::string_view key) {
    if (key == "RPG Config" || key == "config" || key == "config.rpgsave") {
        return "config.rpgsave";
    }
    if (key == "RPG Global" || key == "global" || key == "global.rpgsave") {
        return "global.rpgsave";
    }
    if (key == "RPG Common" || key == "common" || key == "common.rpgsave") {
        return "common.rpgsave";
    }
    if (key == "Achievement: Game" || key == "achievements" || key == "achievements.rpgsave") {
        return "achievements.rpgsave";
    }
    constexpr std::string_view kFilePrefix = "RPG File";
    if (key.size() > kFilePrefix.size() && key.substr(0u, kFilePrefix.size()) == kFilePrefix) {
        int slot = 0;
        if (parse_positive_digits(key.substr(kFilePrefix.size()), slot)) {
            return "file" + std::to_string(slot) + ".rpgsave";
        }
    }
    std::string low;
    low.reserve(key.size());
    for (char c : key) low.push_back(ascii_lower(c));
    if (is_safe_ascii_rpgsave(low)) {
        return low;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    const std::uint64_t h = fnv1a_64(key);
    std::string out = "kv_";
    out.reserve(3u + 16u + 8u);
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(kHex[(h >> shift) & 0xFu]);
    }
    out += ".rpgsave";
    return out;
}

std::string MvSaveStore::resolve_path(std::string_view key) const {
    const std::string fname = key_to_filename(key);
    if (save_dir_.empty()) return fname;
    std::string joined = save_dir_;
    if (joined.back() != '/') joined.push_back('/');
    joined += fname;
    return winter::normalize_fs_path(joined);
}

bool MvSaveStore::is_valid_save_payload(std::span<const std::uint8_t> raw) noexcept {
    if (raw.empty()) return false;
    // RPG Maker MV LZString base64 (or JSON) is printable UTF-8/ASCII without NUL bytes.
    for (std::uint8_t b : raw) {
        if (b == 0u) return false;
        if (b < 0x20u && b != '\t' && b != '\r' && b != '\n') return false;
    }
    return true;
}

bool MvSaveStore::commit_now() const noexcept {
#ifdef __SWITCH__
    if (!starts_with_save_device(save_dir_)) return true;
    ++commit_count_;
    const int rc = fsdevCommitDevice("save");
    if (rc != 0) {
        winter::log_error("MvSaveStore", "fsdevCommitDevice(\"save\") failed: rc=%d", rc);
        return false;
    }
    return true;
#else
    ++commit_count_;
    return true;
#endif
}

void MvSaveStore::record_or_commit() const noexcept {
    if (deferred_commit_) {
        commit_dirty_ = true;
    } else {
        (void)commit_now();
    }
}

#ifndef __SWITCH__
void MvSaveStore::capture_host_stat(CacheEntry& entry) noexcept {
    entry.has_stat = false;
    entry.file_size = 0u;
    entry.mtime_sec = 0;
    entry.mtime_nsec = 0;
    entry.file_ino = 0u;
    if (!entry.exists || entry.path.empty()) return;
    struct stat st{};
    if (::stat(entry.path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0) {
        entry.has_stat = true;
        entry.file_size = static_cast<std::uint64_t>(st.st_size);
        entry.mtime_sec = static_cast<std::int64_t>(st.st_mtim.tv_sec);
        entry.mtime_nsec = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
        entry.file_ino = static_cast<std::uint64_t>(st.st_ino);
    }
}

bool MvSaveStore::is_cache_entry_fresh_host(const CacheEntry& entry) noexcept {
    if (entry.path.empty()) return false;
    const std::string bak = entry.path + ".bak";
    struct stat bak_st{};
    const bool bak_present = (::stat(bak.c_str(), &bak_st) == 0 && S_ISREG(bak_st.st_mode));
    if (entry.exists) {
        if (!entry.has_stat || bak_present) return false;
        struct stat st{};
        if (::stat(entry.path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
            return false;
        }
        return static_cast<std::uint64_t>(st.st_size) == entry.file_size &&
               static_cast<std::int64_t>(st.st_mtim.tv_sec) == entry.mtime_sec &&
               static_cast<std::int64_t>(st.st_mtim.tv_nsec) == entry.mtime_nsec &&
               static_cast<std::uint64_t>(st.st_ino) == entry.file_ino;
    }
    // Negative cache entry: remains fresh as long as neither primary nor .bak grew non-empty on disk.
    if (bak_present && bak_st.st_size > 0) return false;
    struct stat st{};
    if (::stat(entry.path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        return false;
    }
    return true;
}
#endif

MvSaveStore::CacheEntry* MvSaveStore::find_cache_entry(std::string_view path) const noexcept {
    for (CacheEntry& e : cache_) {
        if (e.path == path) {
            return &e;
        }
    }
    return nullptr;
}

void MvSaveStore::erase_cache_path(std::string_view path) const noexcept {
    for (std::size_t i = 0u; i < cache_.size(); ++i) {
        if (cache_[i].path == path) {
            const std::size_t bytes = cache_[i].value.size();
            cache_bytes_ = (cache_bytes_ >= bytes) ? (cache_bytes_ - bytes) : 0u;
            if (i + 1u < cache_.size()) {
                cache_[i] = std::move(cache_.back());
            }
            cache_.pop_back();
            return;
        }
    }
}

void MvSaveStore::put_cache_entry(const std::string& path, std::string value, bool exists) const {
    const std::size_t new_bytes = exists ? value.size() : 0u;
    if (exists && new_bytes > kMaxCacheBytes) {
        erase_cache_path(path);
        return;
    }

    // Remove existing entry for `path` first so LRU eviction math is exact and never evicts self.
    erase_cache_path(path);

    while (!cache_.empty() &&
           (cache_.size() >= kMaxCacheEntries || cache_bytes_ + new_bytes > kMaxCacheBytes)) {
        std::size_t victim = 0u;
        for (std::size_t i = 1u; i < cache_.size(); ++i) {
            if (cache_[i].last_use < cache_[victim].last_use) {
                victim = i;
            }
        }
        const std::size_t vbytes = cache_[victim].value.size();
        cache_bytes_ = (cache_bytes_ >= vbytes) ? (cache_bytes_ - vbytes) : 0u;
        if (victim + 1u < cache_.size()) {
            cache_[victim] = std::move(cache_.back());
        }
        cache_.pop_back();
    }

    CacheEntry entry{};
    entry.path = path;
    entry.exists = exists;
    if (exists) {
        entry.value = std::move(value);
    }
    entry.last_use = ++cache_clock_;
#ifndef __SWITCH__
    capture_host_stat(entry);
#endif
    cache_bytes_ += entry.value.size();
    cache_.push_back(std::move(entry));
}

bool MvSaveStore::save_item(std::string_view key, std::string_view value, std::string& err) {
    err.clear();
    if (save_dir_.empty()) {
        err = "MvSaveStore: empty save directory";
        return false;
    }

    const std::string dst = resolve_path(key);

    // 1. Unchanged-write skip against warm cache (zero disk write, zero NAND commit).
    if (CacheEntry* cached = find_cache_entry(dst)) {
#ifndef __SWITCH__
        if (!is_cache_entry_fresh_host(*cached)) {
            erase_cache_path(dst);
            cached = nullptr;
        }
#endif
        if (cached && cached->exists && cached->value == value) {
            cached->last_use = ++cache_clock_;
            ++unchanged_skip_count_;
            return true;
        }
    } else if (!value.empty()) {
        // Cold store: if target already exists with identical size and no stray .bak,
        // verify bytes once to skip redundant NAND write + commit.
        std::uint64_t disk_sz = 0u;
        std::uint64_t bak_sz = 0u;
        const std::string bak = dst + ".bak";
        if (stat_regular_file_size(dst, disk_sz) && disk_sz == value.size() &&
            !stat_regular_file_size(bak, bak_sz)) {
            std::string existing;
            ++disk_read_count_;
            if (read_exact_file_bytes(dst, value.size(), existing) && existing == value) {
                put_cache_entry(dst, std::move(existing), true);
                ++unchanged_skip_count_;
                return true;
            }
        }
    }

    int io_err = 0;
    if (!winter::ensure_dir_recursive_fat32_safe(save_dir_, &io_err)) {
        err = "MvSaveStore: cannot create save directory " + save_dir_ + ": " +
              winter::format_platform_io_error(io_err);
        return false;
    }
    if (!winter::write_text_atomic(dst, value, &io_err)) {
        erase_cache_path(dst);
        err = "MvSaveStore: atomic write failed for " + dst + ": " +
              winter::format_platform_io_error(io_err);
        return false;
    }
    ++write_count_;
    if (!value.empty()) {
        put_cache_entry(dst, std::string(value), true);
    } else {
        erase_cache_path(dst);
    }
    record_or_commit();
    return true;
}

bool MvSaveStore::load_item(std::string_view key, std::string& out_value) const {
    out_value.clear();
    if (save_dir_.empty()) return false;

    const std::string dst = resolve_path(key);
    if (CacheEntry* cached = find_cache_entry(dst)) {
#ifndef __SWITCH__
        if (!is_cache_entry_fresh_host(*cached)) {
            erase_cache_path(dst);
            cached = nullptr;
        }
#endif
        if (cached) {
            cached->last_use = ++cache_clock_;
            ++cache_hit_count_;
            if (!cached->exists) {
                return false;
            }
            out_value = cached->value;
            return true;
        }
    }

    ++disk_read_count_;
    std::vector<std::uint8_t> bytes;
    bool recovered = false;
    const bool ok = winter::read_bytes_with_bak_recovery(
        dst, bytes,
        [](std::span<const std::uint8_t> raw) noexcept { return is_valid_save_payload(raw); },
        &recovered);
    if (!ok) {
        put_cache_entry(dst, {}, false);
        return false;
    }
    if (recovered) {
        ++recovery_count_;
        record_or_commit();
        winter::log_warn("MvSaveStore", "Recovered %s from .bak", dst.c_str());
    }
    if (!bytes.empty()) {
        out_value.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    put_cache_entry(dst, out_value, true);
    return true;
}

bool MvSaveStore::has_item(std::string_view key) const {
    if (save_dir_.empty()) return false;
    const std::string dst = resolve_path(key);

    if (CacheEntry* cached = find_cache_entry(dst)) {
#ifndef __SWITCH__
        if (!is_cache_entry_fresh_host(*cached)) {
            erase_cache_path(dst);
            cached = nullptr;
        }
#endif
        if (cached) {
            cached->last_use = ++cache_clock_;
            ++cache_hit_count_;
            return cached->exists && !cached->value.empty();
        }
    }

    std::error_code ec;
    if (std::filesystem::is_regular_file(dst, ec) && !ec) {
        const auto sz = std::filesystem::file_size(dst, ec);
        if (!ec && sz > 0u) return true;
    }
    ec.clear();
    const std::string bak = dst + ".bak";
    if (std::filesystem::is_regular_file(bak, ec) && !ec) {
        const auto sz = std::filesystem::file_size(bak, ec);
        if (!ec && sz > 0u) return true;
    }
    put_cache_entry(dst, {}, false);
    return false;
}

bool MvSaveStore::remove_item(std::string_view key) {
    if (save_dir_.empty()) return false;
    const std::string dst = resolve_path(key);
    const std::string bak = dst + ".bak";
    const bool rm_main = (std::remove(dst.c_str()) == 0);
    const bool rm_bak = (std::remove(bak.c_str()) == 0);
    put_cache_entry(dst, {}, false);
    if (rm_main || rm_bak) {
        record_or_commit();
        return true;
    }
    return false;
}

} // namespace winter::mv
