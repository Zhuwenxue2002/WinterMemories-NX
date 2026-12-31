#pragma once

#include "core/FlatContainers.hpp"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

#if defined(__SWITCH__)
extern "C" {
std::uint32_t fsdevGetLastResult(void);
int fileno(std::FILE* stream);
int fsync(int fd);
}
#endif

namespace winter {
namespace detail {

inline std::string normalize_atomic_compare_path(std::string_view raw) {
    std::string s(raw);
    for (char& ch : s) {
        if (ch == '\\') {
            ch = '/';
        }
    }
    const bool has_device = s.contains(":/");
    std::string prefix;
    std::size_t pos = 0u;
    if (const std::size_t dev = s.find(":/"); dev != std::string::npos) {
        prefix = s.substr(0u, dev + 2u);
        pos = dev + 2u;
    } else if (!s.empty() && s[0] == '/') {
        prefix = "/";
        pos = 1u;
    }

    std::vector<std::string> parts;
    while (pos < s.size()) {
        while (pos < s.size() && s[pos] == '/') {
            ++pos;
        }
        if (pos >= s.size()) {
            break;
        }
        const std::size_t next = s.find('/', pos);
        const std::size_t end = (next == std::string::npos) ? s.size() : next;
        const std::string seg = s.substr(pos, end - pos);
        if (seg == ".") {
            // Skip redundant current-directory segment.
        } else if (seg == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (prefix.empty()) {
                parts.push_back(seg);
            }
        } else {
            parts.push_back(seg);
        }
        if (next == std::string::npos) {
            break;
        }
        pos = next + 1u;
    }

    std::string out = prefix;
    for (std::size_t i = 0u; i < parts.size(); ++i) {
        if (i > 0u) {
            out.push_back('/');
        }
        out += parts[i];
    }
    if (has_device) {
        for (char& ch : out) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch + ('a' - 'A'));
            }
        }
    }
    return out;
}

inline bool stat_identity_reliable(const struct stat& st) noexcept {
#if defined(__SWITCH__)
    // Horizon OS fsdev_fstat zeroes st_dev=0 and st_ino=0 on sdmc:/, so POSIX inode
    // comparison and std::filesystem::equivalent falsely match any two distinct files.
    (void)st;
    return false;
#else
    return st.st_ino != 0;
#endif
}

inline bool paths_refer_to_same_existing_file(std::string_view a, std::string_view b) {
    if (a.empty() || b.empty()) {
        return false;
    }
    if (normalize_atomic_compare_path(a) == normalize_atomic_compare_path(b)) {
        return true;
    }
#if !defined(__SWITCH__)
    struct stat st_a{};
    struct stat st_b{};
    const std::string sa(a);
    const std::string sb(b);
    if (::stat(sa.c_str(), &st_a) == 0 && ::stat(sb.c_str(), &st_b) == 0 &&
        stat_identity_reliable(st_a) && stat_identity_reliable(st_b)) {
        return st_a.st_dev == st_b.st_dev && st_a.st_ino == st_b.st_ino;
    }
#endif
    return false;
}

inline std::uint64_t next_atomic_tmp_seq() noexcept {
    static std::atomic<std::uint64_t> seq{0u};
    return seq.fetch_add(1u, std::memory_order_relaxed);
}

inline std::atomic<std::uint64_t> g_atomic_file_write_epoch{1u};

inline bool is_dir_posix(const char* path) noexcept {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st{};
    return ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

inline bool is_regular_file_posix(const char* path) noexcept {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st{};
    return ::stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

inline bool file_size_posix(const char* path, std::uint64_t& out_size) noexcept {
    out_size = 0u;
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st{};
    if (::stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        return false;
    }
    out_size = static_cast<std::uint64_t>(st.st_size);
    return true;
}

inline bool read_file_raw_bytes(const char* path, std::vector<std::uint8_t>& out) {
    out.clear();
    std::uint64_t fsz = 0u;
    if (!file_size_posix(path, fsz)) {
        return false;
    }
    if (fsz > static_cast<std::uint64_t>(256u * 1024u * 1024u)) {
        return false;
    }
    std::FILE* fp = std::fopen(path, "rb");
    if (!fp) {
        return false;
    }
    out.resize(static_cast<std::size_t>(fsz));
    if (fsz > 0u) {
        const std::size_t got = std::fread(out.data(), 1u, out.size(), fp);
        const int err = std::ferror(fp);
        (void)std::fclose(fp);
        if (err != 0 || got != out.size()) {
            out.clear();
            return false;
        }
        return true;
    }
    (void)std::fclose(fp);
    return true;
}

inline int default_rename_fn(const char* from, const char* to) noexcept {
    errno = 0;
    return std::rename(from, to);
}

inline bool flush_and_sync_file(std::FILE* fp) noexcept {
    if (!fp) {
        return false;
    }
    if (std::fflush(fp) != 0) {
        return false;
    }
    const int fd = ::fileno(fp);
    if (fd >= 0) {
        // fsync may return EINVAL/ENOSYS on virtual/FAT devoptab mounts; treat EIO/ENOSPC as fatal.
        errno = 0;
        if (::fsync(fd) != 0) {
            const int err = errno;
            if (err == EIO || err == ENOSPC || err == EROFS || err == EDQUOT) {
                return false;
            }
        }
    }
    return true;
}

} // namespace detail

/** Formats errno (+ Switch fsdevGetLastResult) into a compact diagnostic token. */
inline std::string format_platform_io_error(int err_num) {
    char buf[160]{};
#if defined(__SWITCH__)
    const std::uint32_t fs_rc = ::fsdevGetLastResult();
    if (err_num != 0) {
        const char* msg = std::strerror(err_num);
        std::snprintf(buf, sizeof(buf), "errno=%d(%s) fs=0x%08X", err_num, msg ? msg : "?",
                      static_cast<unsigned>(fs_rc));
    } else {
        std::snprintf(buf, sizeof(buf), "fs=0x%08X", static_cast<unsigned>(fs_rc));
    }
#else
    if (err_num != 0) {
        const char* msg = std::strerror(err_num);
        std::snprintf(buf, sizeof(buf), "errno=%d(%s)", err_num, msg ? msg : "?");
    } else {
        std::snprintf(buf, sizeof(buf), "io_err");
    }
#endif
    return std::string(buf);
}

/** Returns true if two paths refer to the same file without calling std::filesystem::equivalent. */
inline bool same_file_path(std::string_view a, std::string_view b) {
    return detail::paths_refer_to_same_existing_file(a, b);
}

/** Normalizes slashes, collapses consecutive '/', and strips trailing '/' (preserving root '/' and 'dev:/'). */
[[nodiscard]] inline std::string normalize_fs_path(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 1u);
    bool prev_slash = false;
    for (char ch : raw) {
        const char c = (ch == '\\') ? '/' : ch;
        if (c == '/') {
            if (prev_slash) {
                continue;
            }
            prev_slash = true;
        } else {
            prev_slash = false;
        }
        out.push_back(c);
    }
    while (out.size() > 1u && out.back() == '/' && out[out.size() - 2u] != ':') {
        out.pop_back();
    }
    if (!out.empty() && out.back() == ':') {
        out.push_back('/');
    }
    return out;
}

/** Returns normalized parent directory, preserving root '/' and device roots such as 'save:/'. */
[[nodiscard]] inline std::string parent_dir_fs_path(std::string_view raw) {
    const std::string norm = normalize_fs_path(raw);
    const std::size_t pos = norm.rfind('/');
    if (pos == std::string::npos) {
        return {};
    }
    if (pos == 0u) {
        return "/";
    }
    if (norm[pos - 1u] == ':') {
        return norm.substr(0u, pos + 1u);
    }
    return norm.substr(0u, pos);
}

/** Monotonic process-wide counter bumped after every successful atomic write or delete. */
[[nodiscard]] inline std::uint64_t atomic_file_write_epoch() noexcept {
    return detail::g_atomic_file_write_epoch.load(std::memory_order_relaxed);
}

inline void bump_atomic_file_write_epoch() noexcept {
    detail::g_atomic_file_write_epoch.fetch_add(1u, std::memory_order_relaxed);
}

/**
 * Switch/FAT32-safe recursive directory creation using POSIX stat+mkdir.
 * Skips device prefixes such as "sdmc:/" instead of calling std::filesystem::create_directories.
 */
inline bool ensure_dir_recursive_fat32_safe(std::string_view raw,
                                            int* out_errno = nullptr) noexcept {
    if (out_errno) {
        *out_errno = 0;
    }
    const std::string s = normalize_fs_path(raw);
    if (s.empty()) {
        if (out_errno) {
            *out_errno = EINVAL;
        }
        return false;
    }
    if (detail::is_dir_posix(s.c_str())) {
        return true;
    }

    std::size_t pos = 0u;
    if (const std::size_t dev = s.find(":/"); dev != std::string::npos) {
        pos = dev + 2u;
    } else if (s[0] == '/') {
        pos = 1u;
    }
    std::string cur = s.substr(0u, pos);
    while (pos <= s.size()) {
        const std::size_t next = s.find('/', pos);
        const std::size_t end = (next == std::string::npos) ? s.size() : next;
        const std::string seg = s.substr(pos, end - pos);
        if (!seg.empty()) {
            if (!cur.empty() && cur.back() != '/') {
                cur.push_back('/');
            }
            cur += seg;
            if (!detail::is_dir_posix(cur.c_str())) {
                errno = 0;
                if (::mkdir(cur.c_str(), 0755) != 0) {
                    const int mk_err = errno;
                    if (mk_err != EEXIST && !detail::is_dir_posix(cur.c_str())) {
                        if (out_errno) {
                            *out_errno = mk_err;
                        }
                        return false;
                    }
                }
            }
        }
        if (next == std::string::npos) {
            break;
        }
        pos = next + 1u;
    }
    if (detail::is_dir_posix(s.c_str())) {
        return true;
    }
    if (out_errno && *out_errno == 0) {
        *out_errno = (errno != 0) ? errno : EIO;
    }
    return false;
}

/**
 * Crash-safe backup-rollback atomic write for Switch fsdev (FAT32/exFAT) and POSIX:
 *   1. Write complete payload to `<target>.tmp.<seq>`, `fflush` + `fsync`, close & verify size.
 *   2. If `<target>` exists, NEVER delete `<target>` before backing it up: rotate `<target>` to
 *      `<target>.bak` (clearing any stale `.bak` ONLY while `<target>` is verified present).
 *   3. Rename `<target>.tmp.<seq>` -> `<target>`.
 *      - On rename failure: ALWAYS roll back `<target>.bak` -> `<target>` FIRST; NEVER delete
 *        `.tmp` without rolling back (and if rollback itself fails, preserve `.bak` so recovery
 *        on next read restores the previous file!).
 *   4. On rename success: remove `<target>.bak` so no stale backup lingers.
 */
template <typename RenameFn>
inline bool write_bytes_atomic_rollback_with_rename(const std::string& dst_path,
                                                    const void* data,
                                                    std::size_t size,
                                                    RenameFn&& rename_fn,
                                                    int* out_errno = nullptr) {
    if (out_errno) {
        *out_errno = 0;
    }
    const std::string norm_dst = normalize_fs_path(dst_path);
    if (norm_dst.empty() || (size > 0u && !data)) {
        if (out_errno) {
            *out_errno = EINVAL;
        }
        return false;
    }

    const std::string parent_dir = parent_dir_fs_path(norm_dst);
    if (!parent_dir.empty()) {
        int dir_err = 0;
        if (!ensure_dir_recursive_fat32_safe(parent_dir, &dir_err)) {
            if (out_errno) {
                *out_errno = dir_err;
            }
            return false;
        }
    }

    const std::string tmp_path =
        norm_dst + ".tmp." + std::to_string(detail::next_atomic_tmp_seq());
    const std::string bak_path = norm_dst + ".bak";

    // Step 1: Write .tmp, fflush + fsync, close, verify exact byte length on disk.
    std::FILE* fp = std::fopen(tmp_path.c_str(), "wb");
    if (!fp) {
        if (out_errno) {
            *out_errno = errno;
        }
        return false;
    }
    const std::size_t written = (size > 0u) ? std::fwrite(data, 1u, size, fp) : 0u;
    const bool synced = (written == size) && detail::flush_and_sync_file(fp);
    const int closed = std::fclose(fp);
    if (!synced || closed != 0) {
        if (out_errno) {
            *out_errno = (errno != 0) ? errno : EIO;
        }
        (void)std::remove(tmp_path.c_str());
        return false;
    }

    std::uint64_t tmp_sz = 0u;
    if (!detail::file_size_posix(tmp_path.c_str(), tmp_sz) ||
        tmp_sz != static_cast<std::uint64_t>(size)) {
        if (out_errno) {
            *out_errno = EIO;
        }
        (void)std::remove(tmp_path.c_str());
        return false;
    }

    // Step 2: If target already exists, move target -> .bak BEFORE touching target.
    bool backed_up = false;
    const bool had_existing_target = detail::is_regular_file_posix(norm_dst.c_str());
    if (had_existing_target) {
        // Switch FAT32/exFAT returns EEXIST when renaming onto an existing .bak.
        // Remove stale .bak ONLY because norm_dst itself is confirmed present right now.
        if (detail::is_regular_file_posix(bak_path.c_str()) &&
            !detail::paths_refer_to_same_existing_file(norm_dst, bak_path)) {
            (void)std::remove(bak_path.c_str());
        }
        if (rename_fn(norm_dst.c_str(), bak_path.c_str()) != 0) {
            const int bak_err = (errno != 0) ? errno : EIO;
            if (out_errno) {
                *out_errno = bak_err;
            }
            // Original target was NOT removed; safe to discard .tmp.
            if (detail::is_regular_file_posix(norm_dst.c_str())) {
                (void)std::remove(tmp_path.c_str());
            }
            return false;
        }
        backed_up = true;
    }

    // Step 3: Commit .tmp -> target.
    if (rename_fn(tmp_path.c_str(), norm_dst.c_str()) != 0) {
        const int commit_err = (errno != 0) ? errno : EIO;
        if (out_errno) {
            *out_errno = commit_err;
        }
        // CRITICAL: Roll back .bak -> target BEFORE touching .tmp!
        bool rolled_back = !backed_up;
        if (backed_up && detail::is_regular_file_posix(bak_path.c_str())) {
            if (rename_fn(bak_path.c_str(), norm_dst.c_str()) == 0) {
                rolled_back = true;
            } else if (std::rename(bak_path.c_str(), norm_dst.c_str()) == 0) {
                rolled_back = true;
            }
        }
        // Only remove .tmp once target is safely restored (or never existed).
        // If rollback itself failed, preserve BOTH .bak and .tmp so data is never destroyed.
        if (rolled_back) {
            (void)std::remove(tmp_path.c_str());
        }
        return false;
    }

    // Step 4: Commit succeeded; clean up .bak.
    if (backed_up && detail::is_regular_file_posix(bak_path.c_str())) {
        (void)std::remove(bak_path.c_str());
    }
    bump_atomic_file_write_epoch();
    return true;
}

inline bool write_bytes_atomic(const std::string& dst_path,
                               const void* data,
                               std::size_t size,
                               int* out_errno = nullptr) {
    return write_bytes_atomic_rollback_with_rename(dst_path, data, size, detail::default_rename_fn,
                                                   out_errno);
}

inline bool write_text_atomic(const std::string& dst_path,
                              std::string_view text,
                              int* out_errno = nullptr) {
    return write_bytes_atomic(dst_path, text.data(), text.size(), out_errno);
}

/**
 * Reads `path` with automatic `.bak` crash recovery.
 * If `path` is missing (or rejected by `validator`), checks `path + ".bak"`; if valid, restores
 * `path` from `.bak` and returns the recovered bytes.
 */
template <typename ValidatorFn>
inline bool read_bytes_with_bak_recovery(const std::string& path,
                                         std::vector<std::uint8_t>& out,
                                         ValidatorFn&& validator,
                                         bool* out_recovered_from_bak = nullptr) {
    out.clear();
    if (out_recovered_from_bak) {
        *out_recovered_from_bak = false;
    }
    const std::string norm_path = normalize_fs_path(path);
    if (norm_path.empty()) {
        return false;
    }

    std::vector<std::uint8_t> primary;
    if (detail::read_file_raw_bytes(norm_path.c_str(), primary) &&
        validator(std::span<const std::uint8_t>(primary))) {
        out = std::move(primary);
        return true;
    }

    const std::string bak_path = norm_path + ".bak";
    std::vector<std::uint8_t> backup;
    if (!detail::read_file_raw_bytes(bak_path.c_str(), backup) ||
        !validator(std::span<const std::uint8_t>(backup))) {
        return false;
    }

    // Restore primary atomically from backup so subsequent reads find primary healthy.
    if (!detail::is_regular_file_posix(norm_path.c_str())) {
        if (std::rename(bak_path.c_str(), norm_path.c_str()) != 0) {
            (void)write_bytes_atomic(norm_path, backup.data(), backup.size());
        }
    } else {
        (void)write_bytes_atomic(norm_path, backup.data(), backup.size());
    }

    out = std::move(backup);
    if (out_recovered_from_bak) {
        *out_recovered_from_bak = true;
    }
    return true;
}

inline bool read_bytes_with_bak_recovery(const std::string& path,
                                         std::vector<std::uint8_t>& out,
                                         bool* out_recovered_from_bak = nullptr) {
    return read_bytes_with_bak_recovery(
        path, out, [](std::span<const std::uint8_t>) noexcept { return true; },
        out_recovered_from_bak);
}

inline bool read_text_with_bak_recovery(const std::string& path,
                                        std::string& out,
                                        bool* out_recovered_from_bak = nullptr) {
    out.clear();
    std::vector<std::uint8_t> bytes;
    if (!read_bytes_with_bak_recovery(path, bytes, out_recovered_from_bak)) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
}

// ============================================================================
// RFC 8259 string-aware lightweight JSON DOM + atomic config persistence
// Safely handles folder names containing `[` `]` `{` `}` quotes and UTF-8
// (e.g. "[汉化] 冬日狂想曲 [v1.04]").
// ============================================================================

struct JsonValue;
using JsonArray = std::vector<JsonValue>;
using JsonObject = FlatMap<std::string, JsonValue, std::less<>>;

struct JsonValue {
    using Storage = std::variant<std::nullptr_t, bool, std::int64_t, double, std::string,
                                 JsonArray, JsonObject>;

    Storage data{nullptr};

    JsonValue() = default;
    JsonValue(std::nullptr_t) : data(nullptr) {}
    JsonValue(bool b) : data(b) {}
    JsonValue(int v) : data(static_cast<std::int64_t>(v)) {}
    JsonValue(std::int64_t v) : data(v) {}
    JsonValue(double v) : data(v) {}
    JsonValue(const char* s) : data(std::string(s ? s : "")) {}
    JsonValue(std::string s) : data(std::move(s)) {}
    JsonValue(std::string_view sv) : data(std::string(sv)) {}
    JsonValue(JsonArray a) : data(std::move(a)) {}
    JsonValue(JsonObject o) : data(std::move(o)) {}

    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(data); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data); }
    [[nodiscard]] bool is_int() const noexcept { return std::holds_alternative<std::int64_t>(data); }
    [[nodiscard]] bool is_double() const noexcept { return std::holds_alternative<double>(data); }
    [[nodiscard]] bool is_number() const noexcept { return is_int() || is_double(); }
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data); }
    [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<JsonArray>(data); }
    [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<JsonObject>(data); }

    [[nodiscard]] const bool* as_bool() const noexcept { return std::get_if<bool>(&data); }
    [[nodiscard]] const std::int64_t* as_int() const noexcept {
        return std::get_if<std::int64_t>(&data);
    }
    [[nodiscard]] std::optional<double> as_number() const noexcept {
        if (const auto* i = std::get_if<std::int64_t>(&data)) {
            return static_cast<double>(*i);
        }
        if (const auto* d = std::get_if<double>(&data)) {
            return *d;
        }
        return std::nullopt;
    }
    [[nodiscard]] const std::string* as_string() const noexcept {
        return std::get_if<std::string>(&data);
    }
    [[nodiscard]] const JsonArray* as_array() const noexcept {
        return std::get_if<JsonArray>(&data);
    }
    [[nodiscard]] JsonArray* as_array() noexcept { return std::get_if<JsonArray>(&data); }
    [[nodiscard]] const JsonObject* as_object() const noexcept {
        return std::get_if<JsonObject>(&data);
    }
    [[nodiscard]] JsonObject* as_object() noexcept { return std::get_if<JsonObject>(&data); }

    [[nodiscard]] bool operator==(const JsonValue& other) const = default;
};

namespace detail {

class Rfc8259JsonParser {
  public:
    static constexpr int kMaxDepth = 32;

    explicit Rfc8259JsonParser(std::string_view src) noexcept : src_(src) {}

    [[nodiscard]] std::optional<JsonValue> parse_root() {
        skip_ws();
        auto v = parse_value(0);
        if (!v) {
            return std::nullopt;
        }
        skip_ws();
        if (pos_ != src_.size()) {
            return std::nullopt;
        }
        return v;
    }

  private:
    void skip_ws() noexcept {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    static bool decode_hex4(std::string_view s, std::size_t off, std::uint16_t& out) noexcept {
        if (off + 4u > s.size()) {
            return false;
        }
        std::uint16_t v = 0u;
        for (std::size_t i = 0u; i < 4u; ++i) {
            const char c = s[off + i];
            std::uint16_t nib = 0u;
            if (c >= '0' && c <= '9') {
                nib = static_cast<std::uint16_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                nib = static_cast<std::uint16_t>(10 + (c - 'a'));
            } else if (c >= 'A' && c <= 'F') {
                nib = static_cast<std::uint16_t>(10 + (c - 'A'));
            } else {
                return false;
            }
            v = static_cast<std::uint16_t>((v << 4u) | nib);
        }
        out = v;
        return true;
    }

    static void append_utf8(std::string& out, std::uint32_t cp) {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | ((cp >> 6u) & 0x1Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | ((cp >> 12u) & 0x0Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            out.push_back(static_cast<char>(0xF0u | ((cp >> 18u) & 0x07u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    std::optional<std::string> parse_string() {
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            return std::nullopt;
        }
        ++pos_;
        std::string out;
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            const unsigned char u = static_cast<unsigned char>(c);
            if (c == '"') {
                return out;
            }
            if (u < 0x20u) {
                // RFC 8259 forbids unescaped control characters inside strings.
                return std::nullopt;
            }
            if (c == '\\') {
                if (pos_ >= src_.size()) {
                    return std::nullopt;
                }
                const char esc = src_[pos_++];
                switch (esc) {
                case '"':
                case '\\':
                case '/':
                    out.push_back(esc);
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    std::uint16_t u1 = 0u;
                    if (!decode_hex4(src_, pos_, u1)) {
                        return std::nullopt;
                    }
                    pos_ += 4u;
                    std::uint32_t cp = u1;
                    if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                        if (pos_ + 6u > src_.size() || src_[pos_] != '\\' ||
                            src_[pos_ + 1u] != 'u') {
                            return std::nullopt;
                        }
                        std::uint16_t u2 = 0u;
                        if (!decode_hex4(src_, pos_ + 2u, u2) || u2 < 0xDC00u || u2 > 0xDFFFu) {
                            return std::nullopt;
                        }
                        pos_ += 6u;
                        cp = 0x10000u + ((static_cast<std::uint32_t>(u1 - 0xD800u) << 10u) |
                                         static_cast<std::uint32_t>(u2 - 0xDC00u));
                    } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                        return std::nullopt;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    return std::nullopt;
                }
            } else {
                out.push_back(c);
            }
        }
        return std::nullopt;
    }

    std::optional<JsonValue> parse_number() {
        const std::size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= src_.size()) {
            return std::nullopt;
        }
        if (src_[pos_] == '0') {
            ++pos_;
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            return std::nullopt;
        }
        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                return std::nullopt;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                return std::nullopt;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }
        const std::string_view tok = src_.substr(start, pos_ - start);
        if (!is_float) {
            std::int64_t iv = 0;
            const auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), iv);
            if (ec == std::errc{} && ptr == tok.data() + tok.size()) {
                return JsonValue(iv);
            }
        }
        std::string tmp(tok);
        char* end_p = nullptr;
        errno = 0;
        const double dv = std::strtod(tmp.c_str(), &end_p);
        if (errno != 0 || end_p != tmp.c_str() + tmp.size() || !std::isfinite(dv)) {
            return std::nullopt;
        }
        return JsonValue(dv);
    }

    std::optional<JsonValue> parse_array(int depth) {
        if (depth >= kMaxDepth) {
            return std::nullopt;
        }
        ++pos_; // consume '['
        JsonArray arr;
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == ']') {
            ++pos_;
            return JsonValue(std::move(arr));
        }
        while (pos_ < src_.size()) {
            skip_ws();
            auto elem = parse_value(depth + 1);
            if (!elem) {
                return std::nullopt;
            }
            arr.push_back(std::move(*elem));
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < src_.size() && src_[pos_] == ']') {
                ++pos_;
                return JsonValue(std::move(arr));
            }
            return std::nullopt;
        }
        return std::nullopt;
    }

    std::optional<JsonValue> parse_object(int depth) {
        if (depth >= kMaxDepth) {
            return std::nullopt;
        }
        ++pos_; // consume '{'
        JsonObject obj;
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == '}') {
            ++pos_;
            return JsonValue(std::move(obj));
        }
        while (pos_ < src_.size()) {
            skip_ws();
            auto key = parse_string();
            if (!key) {
                return std::nullopt;
            }
            skip_ws();
            if (pos_ >= src_.size() || src_[pos_] != ':') {
                return std::nullopt;
            }
            ++pos_;
            skip_ws();
            auto val = parse_value(depth + 1);
            if (!val) {
                return std::nullopt;
            }
            obj.insert_or_assign(std::move(*key), std::move(*val));
            skip_ws();
            if (pos_ < src_.size() && src_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < src_.size() && src_[pos_] == '}') {
                ++pos_;
                return JsonValue(std::move(obj));
            }
            return std::nullopt;
        }
        return std::nullopt;
    }

    std::optional<JsonValue> parse_value(int depth) {
        if (pos_ >= src_.size()) {
            return std::nullopt;
        }
        const char c = src_[pos_];
        if (c == '"') {
            auto s = parse_string();
            if (!s) {
                return std::nullopt;
            }
            return JsonValue(std::move(*s));
        }
        if (c == '{') {
            return parse_object(depth);
        }
        if (c == '[') {
            return parse_array(depth);
        }
        if (c == 't' && src_.substr(pos_).starts_with("true")) {
            pos_ += 4u;
            return JsonValue(true);
        }
        if (c == 'f' && src_.substr(pos_).starts_with("false")) {
            pos_ += 5u;
            return JsonValue(false);
        }
        if (c == 'n' && src_.substr(pos_).starts_with("null")) {
            pos_ += 4u;
            return JsonValue(nullptr);
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return parse_number();
        }
        return std::nullopt;
    }

    std::string_view src_;
    std::size_t pos_ = 0u;
};

inline void append_json_string_escaped(std::string& out, std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    static constexpr std::string_view kReplacement = "\xEF\xBF\xBD"; // UTF-8 U+FFFD
    auto is_cont = [](unsigned char b) noexcept -> bool {
        return (b & 0xC0u) == 0x80u;
    };

    out.push_back('"');
    std::size_t i = 0u;
    const std::size_t n = s.size();
    while (i < n) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80u) {
            const char c = static_cast<char>(b0);
            switch (c) {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\b':
                out.append("\\b");
                break;
            case '\f':
                out.append("\\f");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
                if (b0 < 0x20u) {
                    out.append("\\u00");
                    out.push_back(kHex[(b0 >> 4u) & 0x0Fu]);
                    out.push_back(kHex[b0 & 0x0Fu]);
                } else {
                    out.push_back(c);
                }
                break;
            }
            ++i;
            continue;
        }

        // 2-byte UTF-8: C2..DF 80..BF (C0..C1 are overlong -> invalid)
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u < n && is_cont(static_cast<unsigned char>(s[i + 1u]))) {
                out.append(s.data() + i, 2u);
                i += 2u;
            } else {
                out.append(kReplacement);
                ++i;
            }
            continue;
        }

        // 3-byte UTF-8:
        //   E0 A0..BF 80..BF (reject overlong E0 80..9F)
        //   E1..EC, EE..EF 80..BF 80..BF
        //   ED 80..9F 80..BF (reject UTF-16 surrogates ED A0..BF)
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            const unsigned char lo = (b0 == 0xE0u) ? 0xA0u : 0x80u;
            const unsigned char hi = (b0 == 0xEDu) ? 0x9Fu : 0xBFu;
            if (i + 1u < n) {
                const unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
                if (b1 >= lo && b1 <= hi) {
                    if (i + 2u < n && is_cont(static_cast<unsigned char>(s[i + 2u]))) {
                        out.append(s.data() + i, 3u);
                        i += 3u;
                    } else {
                        out.append(kReplacement);
                        i += 2u;
                    }
                    continue;
                }
            }
            out.append(kReplacement);
            ++i;
            continue;
        }

        // 4-byte UTF-8:
        //   F0 90..BF 80..BF 80..BF (reject overlong F0 80..8F)
        //   F1..F3 80..BF 80..BF 80..BF
        //   F4 80..8F 80..BF 80..BF (reject > U+10FFFF: F4 90..BF)
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            const unsigned char lo = (b0 == 0xF0u) ? 0x90u : 0x80u;
            const unsigned char hi = (b0 == 0xF4u) ? 0x8Fu : 0xBFu;
            if (i + 1u < n) {
                const unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
                if (b1 >= lo && b1 <= hi) {
                    if (i + 2u < n && is_cont(static_cast<unsigned char>(s[i + 2u]))) {
                        if (i + 3u < n && is_cont(static_cast<unsigned char>(s[i + 3u]))) {
                            out.append(s.data() + i, 4u);
                            i += 4u;
                        } else {
                            out.append(kReplacement);
                            i += 3u;
                        }
                    } else {
                        out.append(kReplacement);
                        i += 2u;
                    }
                    continue;
                }
            }
            out.append(kReplacement);
            ++i;
            continue;
        }

        // Lone continuation bytes (80..BF), overlong leads (C0..C1), or out-of-range (F5..FF)
        out.append(kReplacement);
        ++i;
    }
    out.push_back('"');
}

inline void serialize_json_impl(const JsonValue& v, std::string& out, int indent, int depth) {
    if (v.is_null()) {
        out.append("null");
    } else if (const auto* b = v.as_bool()) {
        out.append(*b ? "true" : "false");
    } else if (const auto* i = v.as_int()) {
        char buf[32]{};
        const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), *i);
        if (ec == std::errc{}) {
            out.append(buf, static_cast<std::size_t>(ptr - buf));
        } else {
            out.push_back('0');
        }
    } else if (v.is_double()) {
        const double d = std::get<double>(v.data);
        if (!std::isfinite(d)) {
            out.append("null");
        } else {
            char buf[64]{};
            const int n = std::snprintf(buf, sizeof(buf), "%.17g", d);
            if (n > 0) {
                out.append(buf, static_cast<std::size_t>(n));
            } else {
                out.push_back('0');
            }
        }
    } else if (const auto* s = v.as_string()) {
        append_json_string_escaped(out, *s);
    } else if (const auto* arr = v.as_array()) {
        out.push_back('[');
        for (std::size_t idx = 0u; idx < arr->size(); ++idx) {
            if (idx > 0u) {
                out.push_back(',');
            }
            if (indent > 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
            }
            serialize_json_impl((*arr)[idx], out, indent, depth + 1);
        }
        if (indent > 0 && !arr->empty()) {
            out.push_back('\n');
            out.append(static_cast<std::size_t>(depth * indent), ' ');
        }
        out.push_back(']');
    } else if (const auto* obj = v.as_object()) {
        out.push_back('{');
        bool first = true;
        for (const auto& [k, val] : *obj) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            if (indent > 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
            }
            append_json_string_escaped(out, k);
            out.append(indent > 0 ? ": " : ":");
            serialize_json_impl(val, out, indent, depth + 1);
        }
        if (indent > 0 && !obj->empty()) {
            out.push_back('\n');
            out.append(static_cast<std::size_t>(depth * indent), ' ');
        }
        out.push_back('}');
    }
}

} // namespace detail

[[nodiscard]] inline std::optional<JsonValue> parse_json(std::string_view src) {
    detail::Rfc8259JsonParser parser(src);
    return parser.parse_root();
}

[[nodiscard]] inline std::string serialize_json(const JsonValue& value, int indent = 2) {
    std::string out;
    detail::serialize_json_impl(value, out, indent, 0);
    if (indent > 0) {
        out.push_back('\n');
    }
    return out;
}

inline bool write_json_config_atomic(const std::string& path,
                                     const JsonObject& obj,
                                     int* out_errno = nullptr) {
    const std::string text = serialize_json(JsonValue(obj), 2);
    return write_text_atomic(path, text, out_errno);
}

inline bool read_json_config_with_recovery(const std::string& path,
                                           JsonObject& out_obj,
                                           bool* out_recovered_from_bak = nullptr) {
    out_obj.clear();
    std::vector<std::uint8_t> bytes;
    std::optional<JsonValue> parsed;
    const bool ok = read_bytes_with_bak_recovery(
        path, bytes,
        [&parsed](std::span<const std::uint8_t> raw) {
            const std::string_view sv(reinterpret_cast<const char*>(raw.data()), raw.size());
            auto v = parse_json(sv);
            if (v && v->is_object()) {
                parsed = std::move(v);
                return true;
            }
            return false;
        },
        out_recovered_from_bak);
    if (!ok || !parsed || !parsed->is_object()) {
        return false;
    }
    out_obj = std::move(*parsed->as_object());
    return true;
}

} // namespace winter
