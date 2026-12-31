#pragma once

#include "audio/AudioDecoder.hpp"
#include "core/FlatContainers.hpp"
#include "vfs/RpgmvCrypto.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace winter::vfs {

// Read-only RPG Maker MV `www/` virtual file system (clean_v104 sample, `romfs:/data`,
// `sdmc:/switch/WinterMemories/data`, or any host path).
//
// Lookup key normalization (normalize_path):
//   1. strip a `?query` suffix (cache-busting plugins), percent-decode `%XX` (MV runs
//      `encodeURIComponent` on picture/audio names, e.g. `Fish_%E4%B8%89%E5%88%BA%E9%B1%BC.png`,
//      while `Nupu_AnimeSetter` passes raw UTF-8 nested paths such as
//      `img/pictures/22/E_结衣_Horizon1.png` — both normalize identically),
//   2. `\` -> `/`, fold duplicate `/`, drop leading `/` and `./` segments, resolve `..`
//      lexically (never escaping the root),
//   3. ASCII lower-case (UTF-8 bytes >= 0x80 untouched).
// Extension fallback (resolve): exact key first, then `.png` <-> `.rpgmvp`,
// `.ogg`/`.m4a` <-> `.rpgmvo`, `.webm`/`.mp4` <-> `.rpgmvm`.
// Encrypted entries are transparently decrypted by read_file()/open_stream() using the key
// parsed from `data/System.json` at mount time; read_raw() returns on-disk bytes.
//
// The host index is immutable after mount (lock-free reads, safe for Core 1 image decode and
// Core 2 audio streaming); the in-memory overlay (highest priority, plaintext logical bytes)
// is mutex-protected and is used for runtime replacements without touching the read-only sample.
class RpgmvVfs {
public:
    RpgmvVfs() = default;
    ~RpgmvVfs() = default;
    RpgmvVfs(const RpgmvVfs&) = delete;
    RpgmvVfs& operator=(const RpgmvVfs&) = delete;

    // `root` is the directory holding `data/System.json` (MV `www/`), or a parent that has a
    // `www/` child. Fails when no `data/System.json` is found. A System.json without a valid
    // key mounts fine (has_key() == false) but encrypted reads then fail.
    bool mount(const std::string& root, std::string& err);
    void clear();

    [[nodiscard]] bool mounted() const noexcept { return !root_.empty(); }
    [[nodiscard]] const std::string& root() const noexcept { return root_; }
    [[nodiscard]] bool has_key() const noexcept { return key_.valid; }
    [[nodiscard]] const RpgmvKey& key() const noexcept { return key_; }
    void set_key(const RpgmvKey& key) noexcept { key_ = key; }

    // Normalized key of the entry that would serve `virtual_path` (overlay first, then the
    // host index, each with extension fallback); nullopt when absent.
    [[nodiscard]] std::optional<std::string> resolve(std::string_view virtual_path) const;
    [[nodiscard]] bool exists(std::string_view virtual_path) const;
    // Logical (decrypted) size in bytes.
    [[nodiscard]] std::optional<std::uint64_t> file_size(std::string_view virtual_path) const;
    // Logical content (auto-decrypts `.rpgmv*`).
    bool read_file(std::string_view virtual_path, std::vector<std::uint8_t>& out, std::string& err) const;
    bool read_text(std::string_view virtual_path, std::string& out, std::string& err) const;
    // On-disk bytes (no decryption). Overlay entries are returned as stored.
    bool read_raw(std::string_view virtual_path, std::vector<std::uint8_t>& out, std::string& err) const;
    // Seekable logical stream (encrypted entries wrapped in RpgmvDecryptStream; never fully
    // buffered).
    std::unique_ptr<audio::IByteStream> open_stream(std::string_view virtual_path, std::string& err) const;
    // MV audio lookup: `audio/bgm/Theme6`, `audio/bgm/Theme6.ogg` or `.m4a` all resolve to
    // `.rpgmvo` (then `.ogg`). Result feeds `audio::AudioStream::open_stream` directly.
    std::unique_ptr<audio::IByteStream> open_audio_stream(std::string_view virtual_path,
                                                          std::string& err) const;
    // Host path for an indexed (non-overlay) entry, e.g. FreeType `FT_New_Face`.
    [[nodiscard]] std::optional<std::string> host_path(std::string_view virtual_path) const;

    // Sorted, de-duplicated normalized keys (host + overlay) starting with normalize(prefix).
    [[nodiscard]] std::vector<std::string> list_entries_with_prefix(std::string_view prefix) const;
    // Visits every indexed host entry (normalized key, on-disk size) in sorted order.
    void for_each_entry(const std::function<void(const std::string&, std::uint64_t)>& fn) const;

    void set_memory_overlay(std::string_view virtual_path, std::vector<std::uint8_t> bytes);
    bool clear_memory_overlay(std::string_view virtual_path);
    void clear_memory_overlay();
    [[nodiscard]] std::size_t overlay_count() const;

    // Overlays a local directory tree (e.g. `样本/switch_overrides/` or an SD-card override
    // folder) onto the mounted host index. Matching keys and their stale same-stem
    // encrypted/plaintext extension counterparts are replaced in `index_`, keeping
    // `indexed_total_bytes()` and any preloaded `data/*.json` cache consistent.
    // Returns the number of regular override files applied (0 if missing, empty, or unmounted).
    std::size_t apply_override_directory(const std::string& override_root);
    [[nodiscard]] std::size_t override_directory_file_count() const noexcept {
        return override_dir_file_count_;
    }

    [[nodiscard]] std::size_t indexed_file_count() const noexcept { return index_.size(); }
    [[nodiscard]] std::uint64_t indexed_total_bytes() const noexcept { return total_bytes_; }

    // Preloads all indexed `data/*.json` logical payloads into an immutable RAM FlatMap
    // (single-threaded startup call before Core 1 / runtime boot -> lock-free reads afterwards).
    std::size_t preload_data_files();
    [[nodiscard]] std::size_t preloaded_data_file_count() const noexcept { return data_cache_.size(); }
    [[nodiscard]] std::uint64_t preloaded_data_bytes() const noexcept { return preloaded_data_bytes_; }
    [[nodiscard]] bool used_binary_index() const noexcept { return used_binary_index_; }

    [[nodiscard]] static std::string url_decode(std::string_view raw);
    [[nodiscard]] static std::string normalize_path(std::string_view raw);
    // Pure lexical relative path (zero syscalls, safe for Horizon `romfs:/` / `sdmc:/` device
    // roots where devkitA64 std::filesystem::relative() misbehaves). Separators are folded;
    // returns "" when `full` is not strictly inside `base`.
    [[nodiscard]] static std::string relative_path_lexical(std::string_view full, std::string_view base);
    // Candidate keys for `normalized_key` in priority order (exact first, then fallbacks).
    [[nodiscard]] static std::vector<std::string> extension_candidates(std::string_view normalized_key);

private:
    struct Location {
        std::string host_path;
        std::uint64_t raw_size = 0u;
        bool encrypted = false;
        bool from_override = false;
    };

    [[nodiscard]] const Location* find_location(const std::string& key) const;
    bool read_location(const Location& loc, std::vector<std::uint8_t>& out, bool decrypt,
                       std::string& err) const;
    std::unique_ptr<audio::IByteStream> open_stream_normalized(const std::string& normalized_key,
                                                               std::string& err,
                                                               bool* out_matched = nullptr) const;

    bool try_load_binary_index(const std::string& base);

    std::string root_;
    RpgmvKey key_{};
    FlatMap<std::string, Location, std::less<>> index_;
    std::uint64_t total_bytes_ = 0u;
    std::size_t override_dir_file_count_ = 0u;
    bool used_binary_index_ = false;
    FlatMap<std::string, std::vector<std::uint8_t>, std::less<>> data_cache_;
    std::uint64_t preloaded_data_bytes_ = 0u;

    mutable std::mutex overlay_mutex_;
    FlatMap<std::string, std::vector<std::uint8_t>, std::less<>> overlay_;
};

} // namespace winter::vfs
