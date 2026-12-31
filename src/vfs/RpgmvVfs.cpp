#include "vfs/RpgmvVfs.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>

namespace winter::vfs {

namespace {

inline constexpr std::string_view kBinaryIndexFilename = "winter_vfs.idx";

inline char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Separator/segment normalization shared by index keys (decode=false: on-disk names are
// literal) and lookups (decode=true: requests may be percent-encoded URLs).
std::string normalize_impl(std::string_view raw, bool decode) {
    std::string decoded;
    if (decode) {
        const std::size_t q = raw.find('?');
        if (q != std::string_view::npos) raw = raw.substr(0u, q);
        decoded = RpgmvVfs::url_decode(raw);
        raw = decoded;
    }
    std::string out;
    out.reserve(raw.size());
    std::size_t i = 0u;
    while (i <= raw.size()) {
        std::size_t j = i;
        while (j < raw.size() && raw[j] != '/' && raw[j] != '\\') ++j;
        const std::string_view seg = raw.substr(i, j - i);
        if (seg.empty() || seg == ".") {
            // skip empty (duplicate / leading / trailing separators) and current-dir segments
        } else if (seg == "..") {
            // lexical parent; never escapes the mount root
            const std::size_t cut = out.rfind('/');
            if (cut == std::string::npos) {
                out.clear();
            } else {
                out.erase(cut);
            }
        } else {
            if (!out.empty()) out.push_back('/');
            for (char c : seg) out.push_back(ascii_lower(c));
        }
        if (j >= raw.size()) break;
        i = j + 1u;
    }
    return out;
}

// `\` -> `/`, fold duplicate `/`, strip trailing `/` while preserving `/` and `dev:/` roots.
std::string fold_slashes(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 1u);
    bool prev_slash = false;
    for (char ch : raw) {
        const char c = (ch == '\\') ? '/' : ch;
        if (c == '/') {
            if (prev_slash) continue;
            prev_slash = true;
        } else {
            prev_slash = false;
        }
        out.push_back(c);
    }
    while (out.size() > 1u && out.back() == '/' && out[out.size() - 2u] != ':') out.pop_back();
    if (!out.empty() && out.back() == ':') out.push_back('/');
    return out;
}

std::string_view extension_of(std::string_view key) noexcept {
    const std::size_t slash = key.rfind('/');
    const std::size_t dot = key.rfind('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return {};
    return key.substr(dot);
}

bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0u; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
    }
    return true;
}

// Pure lexical sibling check (zero syscalls, safe on Horizon device paths):
// when mounting `.../clean_v104`, returns `.../switch_overrides`; otherwise empty.
std::string sibling_switch_overrides_dir(std::string_view base) {
    if (base.empty()) return {};
    const std::size_t slash = base.rfind('/');
    const std::string_view leaf =
        (slash == std::string_view::npos) ? base : base.substr(slash + 1u);
    if (!iequals_ascii(leaf, "clean_v104")) return {};
    if (slash == std::string_view::npos) return "switch_overrides";
    std::string out;
    out.reserve(slash + 17u);
    out.append(base.substr(0u, slash));
    out.append("/switch_overrides");
    return out;
}

// Same-stem encrypted/plaintext extension counterparts.
std::vector<std::string> same_stem_counterparts(std::string_view key) {
    std::vector<std::string> out;
    const std::string_view ext = extension_of(key);
    if (ext.empty()) return out;
    const std::string_view stem = key.substr(0u, key.size() - ext.size());
    auto add = [&](std::string_view e) {
        std::string s;
        s.reserve(stem.size() + e.size());
        s.append(stem);
        s.append(e);
        out.push_back(std::move(s));
    };
    if (ext == ".png") {
        add(".rpgmvp");
    } else if (ext == ".rpgmvp") {
        add(".png");
    } else if (ext == ".ogg") {
        add(".rpgmvo");
        add(".m4a");
    } else if (ext == ".m4a") {
        add(".rpgmvo");
        add(".ogg");
    } else if (ext == ".rpgmvo") {
        add(".ogg");
        add(".m4a");
    } else if (ext == ".webm" || ext == ".mp4") {
        add(".rpgmvm");
    } else if (ext == ".rpgmvm") {
        add(".webm");
        add(".mp4");
    }
    return out;
}

bool is_regular_file_ec(const std::filesystem::path& p) {
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec) && !ec;
}

inline std::uint16_t rd_le16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                      (static_cast<std::uint16_t>(p[1]) << 8));
}

inline std::uint32_t rd_le32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

inline std::uint64_t rd_le64(const std::uint8_t* p) noexcept {
    return static_cast<std::uint64_t>(rd_le32(p)) |
           (static_cast<std::uint64_t>(rd_le32(p + 4u)) << 32);
}

bool read_host_bytes_sized(const std::string& path, std::uint64_t expected_size,
                           std::vector<std::uint8_t>& out) {
    if (expected_size == 0u || expected_size > (512ULL * 1024ULL * 1024ULL)) {
        return false;
    }
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    out.resize(static_cast<std::size_t>(expected_size));
    const std::size_t got = std::fread(out.data(), 1u, out.size(), fp);
    std::fclose(fp);
    if (got != out.size()) {
        out.clear();
        return false;
    }
    return true;
}

bool read_host_bytes(const std::string& path, std::vector<std::uint8_t>& out) {
    out.clear();
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    bool ok = std::fseek(fp, 0, SEEK_END) == 0;
    const long sz = ok ? std::ftell(fp) : -1L;
    ok = ok && sz >= 0L && std::fseek(fp, 0, SEEK_SET) == 0;
    if (ok) {
        out.resize(static_cast<std::size_t>(sz));
        ok = out.empty() || std::fread(out.data(), 1u, out.size(), fp) == out.size();
    }
    std::fclose(fp);
    if (!ok) out.clear();
    return ok;
}

} // namespace

std::string RpgmvVfs::url_decode(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0u; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2u < raw.size()) {
            const int hi = hex_value(raw[i + 1u]);
            const int lo = hex_value(raw[i + 2u]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2u;
                continue;
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

std::string RpgmvVfs::normalize_path(std::string_view raw) { return normalize_impl(raw, true); }

std::string RpgmvVfs::relative_path_lexical(std::string_view full, std::string_view base) {
    const std::string f = fold_slashes(full);
    const std::string b = fold_slashes(base);
    if (f.empty() || b.empty()) return {};
    if (f.size() <= b.size() || f.compare(0u, b.size(), b) != 0) return {};
    if (b.back() == '/') return f.substr(b.size());
    if (f[b.size()] != '/') return {};
    return f.substr(b.size() + 1u);
}

std::vector<std::string> RpgmvVfs::extension_candidates(std::string_view normalized_key) {
    std::vector<std::string> out;
    out.emplace_back(normalized_key);
    const std::string_view ext = extension_of(normalized_key);
    if (ext.empty()) return out;
    const std::string stem(normalized_key.substr(0u, normalized_key.size() - ext.size()));
    auto add = [&](std::string_view e) { out.push_back(stem + std::string(e)); };
    if (ext == ".png") {
        add(".rpgmvp");
    } else if (ext == ".rpgmvp") {
        add(".png");
    } else if (ext == ".ogg") {
        add(".rpgmvo");
    } else if (ext == ".m4a") {
        add(".rpgmvo");
        add(".ogg");
    } else if (ext == ".rpgmvo") {
        add(".ogg");
    } else if (ext == ".webm" || ext == ".mp4") {
        add(".rpgmvm");
    } else if (ext == ".rpgmvm") {
        add(".webm");
        add(".mp4");
    }
    return out;
}

void RpgmvVfs::clear() {
    root_.clear();
    key_ = RpgmvKey{};
    index_.clear();
    total_bytes_ = 0u;
    override_dir_file_count_ = 0u;
    used_binary_index_ = false;
    data_cache_.clear();
    preloaded_data_bytes_ = 0u;
    clear_memory_overlay();
}

bool RpgmvVfs::try_load_binary_index(const std::string& base) {
    static constexpr std::uint8_t kMagic[8] = {'S', 'V', 'F', 'S', '1', 0u, 0u, 0u};
    static constexpr std::size_t kHeaderSize = 20u; // 8 magic + 4 count + 8 total_raw_bytes
    static constexpr std::uint32_t kMaxIndexEntries = 200000u;

    const std::string base_prefix =
        (!base.empty() && base.back() == '/') ? base : (base + "/");
    const std::string idx_path = base_prefix + std::string(kBinaryIndexFilename);

    std::vector<std::uint8_t> buf;
    if (!read_host_bytes(idx_path, buf)) return false;
    if (buf.size() < kHeaderSize || std::memcmp(buf.data(), kMagic, sizeof(kMagic)) != 0) {
        return false;
    }

    const std::uint32_t count = rd_le32(buf.data() + 8u);
    const std::uint64_t total_raw = rd_le64(buf.data() + 12u);
    if (count == 0u || count > kMaxIndexEntries) return false;

    std::vector<std::string> keys;
    std::vector<Location> values;
    keys.reserve(count);
    values.reserve(count);

    std::size_t pos = kHeaderSize;
    std::uint64_t sum_raw = 0u;
    for (std::uint32_t i = 0u; i < count; ++i) {
        if (pos + 13u > buf.size()) return false;
        const std::uint16_t key_len = rd_le16(buf.data() + pos);
        const std::uint16_t rel_len = rd_le16(buf.data() + pos + 2u);
        const std::uint64_t raw_size = rd_le64(buf.data() + pos + 4u);
        const std::uint8_t enc = buf[pos + 12u];
        pos += 13u;

        if (key_len == 0u || rel_len == 0u || (enc != 0u && enc != 1u)) return false;
        if (pos + static_cast<std::size_t>(key_len) + static_cast<std::size_t>(rel_len) > buf.size()) {
            return false;
        }
        std::string key(reinterpret_cast<const char*>(buf.data() + pos), key_len);
        pos += key_len;
        std::string_view rel(reinterpret_cast<const char*>(buf.data() + pos), rel_len);
        pos += rel_len;

        if (!keys.empty() && !(keys.back() < key)) return false; // Must be strictly sorted unique
        if (rel.front() == '/' || rel.find("..") != std::string_view::npos) return false;

        Location loc{};
        loc.host_path.reserve(base_prefix.size() + rel.size());
        loc.host_path.append(base_prefix);
        loc.host_path.append(rel);
        loc.raw_size = raw_size;
        loc.encrypted = (enc != 0u);
        sum_raw += raw_size;

        keys.push_back(std::move(key));
        values.push_back(std::move(loc));
    }
    if (pos != buf.size()) return false;

    index_ = FlatMap<std::string, Location, std::less<>>(sorted_unique, std::move(keys), std::move(values));
    total_bytes_ = (total_raw > 0u) ? total_raw : sum_raw;
    used_binary_index_ = true;
    return true;
}

bool RpgmvVfs::mount(const std::string& root, std::string& err) {
    clear();
    if (root.empty()) {
        err = "RpgmvVfs: empty root";
        return false;
    }
    std::string base = fold_slashes(root);
    {
        const std::filesystem::path b(base);
        if (!is_regular_file_ec(b / "data" / "System.json")) {
            if (is_regular_file_ec(b / "www" / "data" / "System.json")) {
                base = fold_slashes(base + "/www");
            } else {
                err = "RpgmvVfs: data/System.json not found under " + root;
                return false;
            }
        }
    }

    // 1. Prefer offline SVFS1 binary index (zero directory walk); fall back to directory walk.
    if (!try_load_binary_index(base)) {
        std::vector<std::pair<std::string, Location>> entries;
        entries.reserve(70000u);
        std::uint64_t total = 0u;
        {
            std::error_code ec;
            std::filesystem::recursive_directory_iterator it(
                std::filesystem::path(base), std::filesystem::directory_options::skip_permission_denied, ec);
            const std::filesystem::recursive_directory_iterator end;
            while (!ec && it != end) {
                std::error_code sec;
                if (it->is_regular_file(sec) && !sec) {
                    const std::string host = it->path().string();
                    const std::string rel = relative_path_lexical(host, base);
                    std::error_code zec;
                    const auto sz = it->file_size(zec);
                    if (!rel.empty() && !zec) {
                        std::string key = normalize_impl(rel, false);
                        if (key != kBinaryIndexFilename) {
                            Location loc{};
                            loc.host_path = host;
                            loc.raw_size = static_cast<std::uint64_t>(sz);
                            loc.encrypted = is_rpgmv_encrypted_path(key);
                            total += loc.raw_size;
                            entries.emplace_back(std::move(key), std::move(loc));
                        }
                    }
                }
                it.increment(ec);
            }
            if (ec) {
                err = "RpgmvVfs: directory walk failed under " + base + ": " + ec.message();
                return false;
            }
        }
        // Sort by key, then by host path so case-colliding names resolve deterministically.
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            if (a.first != b.first) return a.first < b.first;
            return a.second.host_path < b.second.host_path;
        });
        std::vector<std::string> keys;
        std::vector<Location> values;
        keys.reserve(entries.size());
        values.reserve(entries.size());
        for (auto& e : entries) {
            if (!keys.empty() && keys.back() == e.first) continue; // first (sorted) wins
            keys.push_back(std::move(e.first));
            values.push_back(std::move(e.second));
        }
        entries.clear();
        entries.shrink_to_fit();
        index_ = FlatMap<std::string, Location, std::less<>>(sorted_unique, std::move(keys), std::move(values));
        total_bytes_ = total;
        used_binary_index_ = false;
    }
    root_ = base;

    // 1b. Auto-apply sibling `switch_overrides/` when mounting the read-only `clean_v104` sample.
    const std::string auto_override = sibling_switch_overrides_dir(base);
    if (!auto_override.empty()) {
        (void)apply_override_directory(auto_override);
    }

    // 2. Encryption key from data/System.json (missing/invalid key => has_key() == false).
    std::string text;
    std::string rerr;
    if (!read_text("data/System.json", text, rerr)) {
        err = "RpgmvVfs: " + rerr;
        clear();
        return false;
    }
    RpgmvKey key{};
    std::string kerr;
    if (parse_system_json_key(text, key, kerr)) key_ = key;
    return true;
}

std::size_t RpgmvVfs::apply_override_directory(const std::string& override_root) {
    if (!mounted() || override_root.empty()) return 0u;
    const std::string ov_base = fold_slashes(override_root);
    if (ov_base.empty()) return 0u;

    std::error_code ec;
    const std::filesystem::path ov_path(ov_base);
    if (!std::filesystem::is_directory(ov_path, ec) || ec) return 0u;

    std::vector<std::pair<std::string, Location>> entries;
    {
        std::filesystem::recursive_directory_iterator it(
            ov_path, std::filesystem::directory_options::skip_permission_denied, ec);
        const std::filesystem::recursive_directory_iterator end;
        while (!ec && it != end) {
            std::error_code sec;
            if (it->is_regular_file(sec) && !sec) {
                const std::string host = it->path().string();
                const std::string rel = relative_path_lexical(host, ov_base);
                std::error_code zec;
                const auto sz = it->file_size(zec);
                if (!rel.empty() && !zec) {
                    std::string key = normalize_impl(rel, false);
                    if (!key.empty() && key != kBinaryIndexFilename) {
                        Location loc{};
                        loc.host_path = host;
                        loc.raw_size = static_cast<std::uint64_t>(sz);
                        loc.encrypted = is_rpgmv_encrypted_path(key);
                        loc.from_override = true;
                        entries.emplace_back(std::move(key), std::move(loc));
                    }
                }
            }
            it.increment(ec);
        }
    }
    if (entries.empty()) return 0u;

    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        return a.second.host_path < b.second.host_path;
    });

    std::vector<std::pair<std::string, Location>> unique_entries;
    unique_entries.reserve(entries.size());
    std::vector<std::string> override_keys;
    override_keys.reserve(entries.size());
    for (auto& e : entries) {
        if (!override_keys.empty() && override_keys.back() == e.first) continue;
        override_keys.push_back(e.first);
        unique_entries.push_back(std::move(e));
    }
    entries.clear();

    for (auto& [key, loc] : unique_entries) {
        // Drop stale same-stem encrypted/plaintext counterparts unless explicitly supplied too.
        for (const std::string& alt : same_stem_counterparts(key)) {
            if (std::binary_search(override_keys.begin(), override_keys.end(), alt)) {
                continue;
            }
            const auto alt_it = index_.find(alt);
            if (alt_it != index_.end()) {
                const std::uint64_t alt_sz = alt_it->second.raw_size;
                total_bytes_ = (total_bytes_ >= alt_sz) ? (total_bytes_ - alt_sz) : 0u;
                if (alt_it->second.from_override && override_dir_file_count_ > 0u) {
                    --override_dir_file_count_;
                }
                index_.erase(alt_it);
            }
            if (!data_cache_.empty()) {
                const auto cache_it = data_cache_.find(alt);
                if (cache_it != data_cache_.end()) {
                    const std::uint64_t csz = static_cast<std::uint64_t>(cache_it->second.size());
                    preloaded_data_bytes_ =
                        (preloaded_data_bytes_ >= csz) ? (preloaded_data_bytes_ - csz) : 0u;
                    data_cache_.erase(cache_it);
                }
            }
        }

        const auto existing = index_.find(key);
        if (existing != index_.end()) {
            const std::uint64_t old_sz = existing->second.raw_size;
            total_bytes_ = (total_bytes_ >= old_sz) ? (total_bytes_ - old_sz) : 0u;
            if (!existing->second.from_override) {
                ++override_dir_file_count_;
            }
            total_bytes_ += loc.raw_size;
            existing->second = loc;
        } else {
            total_bytes_ += loc.raw_size;
            ++override_dir_file_count_;
            index_.insert_or_assign(key, loc);
        }

        if (!data_cache_.empty()) {
            const auto cache_it = data_cache_.find(key);
            if (cache_it != data_cache_.end()) {
                const std::uint64_t old_csz = static_cast<std::uint64_t>(cache_it->second.size());
                preloaded_data_bytes_ =
                    (preloaded_data_bytes_ >= old_csz) ? (preloaded_data_bytes_ - old_csz) : 0u;
                std::vector<std::uint8_t> refreshed;
                std::string dummy_err;
                if (read_location(loc, refreshed, true, dummy_err)) {
                    preloaded_data_bytes_ += static_cast<std::uint64_t>(refreshed.size());
                    cache_it->second = std::move(refreshed);
                } else {
                    data_cache_.erase(cache_it);
                }
            }
        }
    }

    return unique_entries.size();
}

std::size_t RpgmvVfs::preload_data_files() {
    data_cache_.clear();
    preloaded_data_bytes_ = 0u;
    if (!mounted()) return 0u;

    const auto& idx_keys = index_.keys();
    const auto& idx_vals = index_.values();
    std::vector<std::string> keys;
    std::vector<std::vector<std::uint8_t>> payloads;
    keys.reserve(200u);
    payloads.reserve(200u);

    std::string err;
    for (std::size_t i = 0u; i < idx_keys.size(); ++i) {
        const std::string& k = idx_keys[i];
        if (k.size() > 10u && k.compare(0u, 5u, "data/") == 0 &&
            k.compare(k.size() - 5u, 5u, ".json") == 0) {
            std::vector<std::uint8_t> bytes;
            if (read_location(idx_vals[i], bytes, true, err)) {
                preloaded_data_bytes_ += static_cast<std::uint64_t>(bytes.size());
                keys.push_back(k);
                payloads.push_back(std::move(bytes));
            }
        }
    }
    data_cache_ = FlatMap<std::string, std::vector<std::uint8_t>, std::less<>>(
        sorted_unique, std::move(keys), std::move(payloads));
    return data_cache_.size();
}

const RpgmvVfs::Location* RpgmvVfs::find_location(const std::string& key) const {
    const auto it = index_.find(key);
    return it == index_.end() ? nullptr : &it->second;
}

std::optional<std::string> RpgmvVfs::resolve(std::string_view virtual_path) const {
    const auto cands = extension_candidates(normalize_path(virtual_path));
    {
        std::lock_guard<std::mutex> lk(overlay_mutex_);
        for (const auto& c : cands) {
            if (overlay_.contains(c)) return c;
        }
    }
    for (const auto& c : cands) {
        if (index_.contains(c)) return c;
    }
    return std::nullopt;
}

bool RpgmvVfs::exists(std::string_view virtual_path) const { return resolve(virtual_path).has_value(); }

std::optional<std::uint64_t> RpgmvVfs::file_size(std::string_view virtual_path) const {
    const auto cands = extension_candidates(normalize_path(virtual_path));
    {
        std::lock_guard<std::mutex> lk(overlay_mutex_);
        for (const auto& c : cands) {
            const auto it = overlay_.find(c);
            if (it != overlay_.end()) return static_cast<std::uint64_t>(it->second.size());
        }
    }
    for (const auto& c : cands) {
        if (const Location* loc = find_location(c)) {
            if (!loc->encrypted) return loc->raw_size;
            return loc->raw_size >= kRpgmvHeaderSize ? loc->raw_size - kRpgmvHeaderSize : 0u;
        }
    }
    return std::nullopt;
}

bool RpgmvVfs::read_location(const Location& loc, std::vector<std::uint8_t>& out, bool decrypt,
                             std::string& err) const {
    out.clear();
    const bool sized_ok =
        (loc.raw_size > 0u) && read_host_bytes_sized(loc.host_path, loc.raw_size, out);
    if (!sized_ok && !read_host_bytes(loc.host_path, out)) {
        err = "cannot read file: " + loc.host_path;
        return false;
    }
    if (!decrypt || !loc.encrypted) return true;
    std::vector<std::uint8_t> plain;
    if (!decrypt_rpgmv(out, key_, plain, err)) {
        out.clear();
        err += " (" + loc.host_path + ")";
        return false;
    }
    out = std::move(plain);
    return true;
}

bool RpgmvVfs::read_file(std::string_view virtual_path, std::vector<std::uint8_t>& out,
                         std::string& err) const {
    out.clear();
    const std::string norm = normalize_path(virtual_path);
    const auto cands = extension_candidates(norm);
    {
        std::lock_guard<std::mutex> lk(overlay_mutex_);
        for (const auto& c : cands) {
            const auto it = overlay_.find(c);
            if (it != overlay_.end()) {
                out = it->second;
                return true;
            }
        }
    }
    if (!data_cache_.empty()) {
        for (const auto& c : cands) {
            const auto it = data_cache_.find(c);
            if (it != data_cache_.end()) {
                out = it->second;
                return true;
            }
        }
    }
    for (const auto& c : cands) {
        if (const Location* loc = find_location(c)) return read_location(*loc, out, true, err);
    }
    err = "file not found: " + norm;
    return false;
}

bool RpgmvVfs::read_text(std::string_view virtual_path, std::string& out, std::string& err) const {
    out.clear();
    const std::string norm = normalize_path(virtual_path);
    const auto cands = extension_candidates(norm);
    {
        std::lock_guard<std::mutex> lk(overlay_mutex_);
        for (const auto& c : cands) {
            const auto it = overlay_.find(c);
            if (it != overlay_.end()) {
                if (!it->second.empty()) {
                    out.assign(reinterpret_cast<const char*>(it->second.data()), it->second.size());
                }
                return true;
            }
        }
    }
    if (!data_cache_.empty()) {
        for (const auto& c : cands) {
            const auto it = data_cache_.find(c);
            if (it != data_cache_.end()) {
                if (!it->second.empty()) {
                    out.assign(reinterpret_cast<const char*>(it->second.data()), it->second.size());
                }
                return true;
            }
        }
    }
    std::vector<std::uint8_t> bytes;
    for (const auto& c : cands) {
        if (const Location* loc = find_location(c)) {
            if (!read_location(*loc, bytes, true, err)) return false;
            if (!bytes.empty()) {
                out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            }
            return true;
        }
    }
    err = "file not found: " + norm;
    return false;
}

bool RpgmvVfs::read_raw(std::string_view virtual_path, std::vector<std::uint8_t>& out,
                        std::string& err) const {
    out.clear();
    const std::string norm = normalize_path(virtual_path);
    const auto cands = extension_candidates(norm);
    {
        std::lock_guard<std::mutex> lk(overlay_mutex_);
        for (const auto& c : cands) {
            const auto it = overlay_.find(c);
            if (it != overlay_.end()) {
                out = it->second;
                return true;
            }
        }
    }
    for (const auto& c : cands) {
        if (const Location* loc = find_location(c)) return read_location(*loc, out, false, err);
    }
    err = "file not found: " + norm;
    return false;
}

std::unique_ptr<audio::IByteStream> RpgmvVfs::open_stream_normalized(
    const std::string& normalized_key, std::string& err, bool* out_matched) const {
    if (out_matched) *out_matched = false;
    const auto cands = extension_candidates(normalized_key);
    {
        std::lock_guard<std::mutex> lk(overlay_mutex_);
        for (const auto& c : cands) {
            const auto it = overlay_.find(c);
            if (it != overlay_.end()) {
                if (out_matched) *out_matched = true;
                return make_memory_stream(it->second);
            }
        }
    }
    for (const auto& c : cands) {
        const Location* loc = find_location(c);
        if (!loc) continue;
        if (out_matched) *out_matched = true;
        auto fs = open_file_stream(loc->host_path, err);
        if (!fs) return nullptr;
        if (!loc->encrypted) return fs;
        auto dec = RpgmvDecryptStream::open(std::move(fs), key_, err);
        if (!dec) {
            err += " (" + loc->host_path + ")";
            return nullptr;
        }
        return dec;
    }
    err = "file not found: " + normalized_key;
    return nullptr;
}

std::unique_ptr<audio::IByteStream> RpgmvVfs::open_stream(std::string_view virtual_path,
                                                          std::string& err) const {
    return open_stream_normalized(normalize_path(virtual_path), err);
}

std::unique_ptr<audio::IByteStream> RpgmvVfs::open_audio_stream(std::string_view virtual_path,
                                                                std::string& err) const {
    const std::string norm = normalize_path(virtual_path);
    const std::string_view ext = extension_of(norm);
    if (ext == ".rpgmvo" || ext == ".ogg" || ext == ".m4a") {
        return open_stream_normalized(norm, err);
    }
    // MV passes extension-less names (`audio/se/Cursor1`); try encrypted first, then plain.
    bool matched = false;
    if (auto s = open_stream_normalized(norm + ".rpgmvo", err, &matched)) return s;
    if (matched) return nullptr; // Preserve decryption/open error on an existing .rpgmvo.
    std::string err2;
    if (auto s = open_stream_normalized(norm + ".ogg", err2, &matched)) {
        err.clear();
        return s;
    }
    if (matched) {
        err = std::move(err2);
        return nullptr;
    }
    err = "audio not found: " + norm;
    return nullptr;
}

std::optional<std::string> RpgmvVfs::host_path(std::string_view virtual_path) const {
    for (const auto& c : extension_candidates(normalize_path(virtual_path))) {
        if (const Location* loc = find_location(c)) return loc->host_path;
    }
    return std::nullopt;
}

std::vector<std::string> RpgmvVfs::list_entries_with_prefix(std::string_view prefix) const {
    const std::string p = normalize_path(prefix);
    std::vector<std::string> out;
    const auto& keys = index_.keys();
    for (auto it = std::lower_bound(keys.begin(), keys.end(), p); it != keys.end(); ++it) {
        if (it->compare(0u, p.size(), p) != 0) break;
        out.push_back(*it);
    }
    {
        std::lock_guard<std::mutex> lk(overlay_mutex_);
        for (const auto& k : overlay_.keys()) {
            if (k.compare(0u, p.size(), p) == 0) out.push_back(k);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void RpgmvVfs::for_each_entry(const std::function<void(const std::string&, std::uint64_t)>& fn) const {
    if (!fn) return;
    const auto& keys = index_.keys();
    const auto& vals = index_.values();
    for (std::size_t i = 0u; i < keys.size(); ++i) fn(keys[i], vals[i].raw_size);
}

void RpgmvVfs::set_memory_overlay(std::string_view virtual_path, std::vector<std::uint8_t> bytes) {
    std::string key = normalize_path(virtual_path);
    std::lock_guard<std::mutex> lk(overlay_mutex_);
    overlay_.insert_or_assign(std::move(key), std::move(bytes));
}

bool RpgmvVfs::clear_memory_overlay(std::string_view virtual_path) {
    const std::string key = normalize_path(virtual_path);
    std::lock_guard<std::mutex> lk(overlay_mutex_);
    return overlay_.erase(key) > 0u;
}

void RpgmvVfs::clear_memory_overlay() {
    std::lock_guard<std::mutex> lk(overlay_mutex_);
    overlay_.clear();
}

std::size_t RpgmvVfs::overlay_count() const {
    std::lock_guard<std::mutex> lk(overlay_mutex_);
    return overlay_.size();
}

} // namespace winter::vfs
