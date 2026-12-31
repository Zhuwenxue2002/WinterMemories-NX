#include "vfs/RpgmvCrypto.hpp"

#include "core/AtomicFile.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

namespace winter::vfs {

namespace {

int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool ends_with_ci(std::string_view s, std::string_view suffix) noexcept {
    if (s.size() < suffix.size()) return false;
    const std::size_t off = s.size() - suffix.size();
    for (std::size_t i = 0u; i < suffix.size(); ++i) {
        if (ascii_lower(s[off + i]) != suffix[i]) return false;
    }
    return true;
}

class MemoryStream final : public audio::IByteStream {
public:
    explicit MemoryStream(std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)) {}

    std::size_t read(void* dst, std::size_t n) override {
        if (!dst || n == 0u) return 0u;
        const std::int64_t total = static_cast<std::int64_t>(bytes_.size());
        if (pos_ >= total) return 0u;
        const std::size_t take =
            static_cast<std::size_t>(std::min<std::int64_t>(static_cast<std::int64_t>(n), total - pos_));
        std::memcpy(dst, bytes_.data() + pos_, take);
        pos_ += static_cast<std::int64_t>(take);
        return take;
    }
    bool seek(std::int64_t off, int whence) override {
        std::int64_t base = 0;
        if (whence == SEEK_CUR) {
            base = pos_;
        } else if (whence == SEEK_END) {
            base = static_cast<std::int64_t>(bytes_.size());
        } else if (whence != SEEK_SET) {
            return false;
        }
        if ((off > 0 && base > std::numeric_limits<std::int64_t>::max() - off)) return false;
        const std::int64_t next = base + off;
        if (next < 0 || next > static_cast<std::int64_t>(bytes_.size())) return false;
        pos_ = next;
        return true;
    }
    std::int64_t tell() const override { return pos_; }
    std::int64_t size() const override { return static_cast<std::int64_t>(bytes_.size()); }

private:
    std::vector<std::uint8_t> bytes_;
    std::int64_t pos_ = 0;
};

class HostFileStream final : public audio::IByteStream {
public:
    HostFileStream(std::FILE* fp, std::int64_t size) : fp_(fp), size_(size) {}
    ~HostFileStream() override {
        if (fp_) std::fclose(fp_);
    }
    HostFileStream(const HostFileStream&) = delete;
    HostFileStream& operator=(const HostFileStream&) = delete;

    std::size_t read(void* dst, std::size_t n) override {
        if (!dst || n == 0u || pos_ >= size_) return 0u;
        const std::size_t take =
            static_cast<std::size_t>(std::min<std::int64_t>(static_cast<std::int64_t>(n), size_ - pos_));
        const std::size_t got = std::fread(dst, 1u, take, fp_);
        pos_ += static_cast<std::int64_t>(got);
        return got;
    }
    bool seek(std::int64_t off, int whence) override {
        std::int64_t base = 0;
        if (whence == SEEK_CUR) {
            base = pos_;
        } else if (whence == SEEK_END) {
            base = size_;
        } else if (whence != SEEK_SET) {
            return false;
        }
        if ((off > 0 && base > std::numeric_limits<std::int64_t>::max() - off)) return false;
        const std::int64_t next = base + off;
        if (next < 0 || next > size_) return false;
        if (std::fseek(fp_, static_cast<long>(next), SEEK_SET) != 0) return false;
        pos_ = next;
        return true;
    }
    std::int64_t tell() const override { return pos_; }
    std::int64_t size() const override { return size_; }

private:
    std::FILE* fp_ = nullptr;
    std::int64_t size_ = 0;
    std::int64_t pos_ = 0;
};

// Reads exactly `n` bytes (looping over short reads). Returns bytes actually read.
std::size_t read_fully(audio::IByteStream& s, std::uint8_t* dst, std::size_t n) {
    std::size_t got = 0u;
    while (got < n) {
        const std::size_t r = s.read(dst + got, n - got);
        if (r == 0u) break;
        got += r;
    }
    return got;
}

} // namespace

std::string RpgmvKey::to_hex() const {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(kRpgmvKeySize * 2u);
    for (std::uint8_t b : bytes) {
        out.push_back(kDigits[(b >> 4) & 0x0Fu]);
        out.push_back(kDigits[b & 0x0Fu]);
    }
    return out;
}

bool parse_encryption_key_hex(std::string_view hex, RpgmvKey& out) noexcept {
    out = RpgmvKey{};
    if (hex.size() != kRpgmvKeySize * 2u) return false;
    for (std::size_t i = 0u; i < kRpgmvKeySize; ++i) {
        const int hi = hex_nibble(hex[i * 2u]);
        const int lo = hex_nibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) {
            out = RpgmvKey{};
            return false;
        }
        out.bytes[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    out.valid = true;
    return true;
}

bool parse_system_json_key(std::string_view system_json_text, RpgmvKey& out, std::string& err) {
    out = RpgmvKey{};
    // Tolerate a UTF-8 BOM (some editors re-save System.json with one).
    if (system_json_text.size() >= 3u && static_cast<unsigned char>(system_json_text[0]) == 0xEFu &&
        static_cast<unsigned char>(system_json_text[1]) == 0xBBu &&
        static_cast<unsigned char>(system_json_text[2]) == 0xBFu) {
        system_json_text.remove_prefix(3u);
    }
    const auto root = winter::parse_json(system_json_text);
    if (!root || !root->is_object()) {
        err = "System.json is not a valid JSON object";
        return false;
    }
    const JsonObject& obj = *root->as_object();
    const auto it = obj.find("encryptionKey");
    if (it == obj.end() || !it->second.is_string()) {
        err = "System.json has no string \"encryptionKey\"";
        return false;
    }
    if (!parse_encryption_key_hex(*it->second.as_string(), out)) {
        err = "System.json \"encryptionKey\" is not 32 hex digits";
        return false;
    }
    return true;
}

bool has_rpgmv_header(std::span<const std::uint8_t> bytes) noexcept {
    return bytes.size() >= kRpgmvHeaderSize &&
           std::memcmp(bytes.data(), kRpgmvHeader.data(), kRpgmvHeaderSize) == 0;
}

bool is_rpgmv_encrypted_path(std::string_view path) noexcept {
    return ends_with_ci(path, ".rpgmvp") || ends_with_ci(path, ".rpgmvo") ||
           ends_with_ci(path, ".rpgmvm");
}

bool decrypt_rpgmv(std::span<const std::uint8_t> encrypted, const RpgmvKey& key,
                   std::vector<std::uint8_t>& out, std::string& err) {
    out.clear();
    if (!key.valid) {
        err = "RPGMV decrypt: no valid encryption key";
        return false;
    }
    if (encrypted.size() < kRpgmvHeaderSize) {
        err = "RPGMV decrypt: truncated header";
        return false;
    }
    if (!has_rpgmv_header(encrypted)) {
        err = "RPGMV decrypt: header mismatch";
        return false;
    }
    out.assign(encrypted.begin() + static_cast<std::ptrdiff_t>(kRpgmvHeaderSize), encrypted.end());
    const std::size_t n = std::min(out.size(), kRpgmvKeySize);
    for (std::size_t i = 0u; i < n; ++i) out[i] ^= key.bytes[i];
    return true;
}

bool encrypt_rpgmv(std::span<const std::uint8_t> plain, const RpgmvKey& key,
                   std::vector<std::uint8_t>& out, std::string& err) {
    out.clear();
    if (!key.valid) {
        err = "RPGMV encrypt: no valid encryption key";
        return false;
    }
    out.reserve(plain.size() + kRpgmvHeaderSize);
    out.insert(out.end(), kRpgmvHeader.begin(), kRpgmvHeader.end());
    out.insert(out.end(), plain.begin(), plain.end());
    const std::size_t n = std::min(plain.size(), kRpgmvKeySize);
    for (std::size_t i = 0u; i < n; ++i) out[kRpgmvHeaderSize + i] ^= key.bytes[i];
    return true;
}

std::unique_ptr<audio::IByteStream> make_memory_stream(std::vector<std::uint8_t> bytes) {
    return std::make_unique<MemoryStream>(std::move(bytes));
}

std::unique_ptr<audio::IByteStream> open_file_stream(const std::string& path, std::string& err) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        err = "cannot open file: " + path;
        return nullptr;
    }
    long sz = -1L;
    if (std::fseek(fp, 0, SEEK_END) == 0) sz = std::ftell(fp);
    if (sz < 0L || std::fseek(fp, 0, SEEK_SET) != 0) {
        std::fclose(fp);
        err = "cannot determine file size: " + path;
        return nullptr;
    }
    return std::make_unique<HostFileStream>(fp, static_cast<std::int64_t>(sz));
}

std::unique_ptr<RpgmvDecryptStream> RpgmvDecryptStream::open(std::unique_ptr<audio::IByteStream> encrypted,
                                                             const RpgmvKey& key, std::string& err) {
    if (!encrypted) {
        err = "RPGMV stream: null source";
        return nullptr;
    }
    if (!key.valid) {
        err = "RPGMV stream: no valid encryption key";
        return nullptr;
    }
    const std::int64_t total = encrypted->size();
    if (total < static_cast<std::int64_t>(kRpgmvHeaderSize) || !encrypted->seek(0, SEEK_SET)) {
        err = "RPGMV stream: truncated header";
        return nullptr;
    }
    std::array<std::uint8_t, kRpgmvHeaderSize + kRpgmvKeySize> buf{};
    const std::size_t want = static_cast<std::size_t>(
        std::min<std::int64_t>(total, static_cast<std::int64_t>(buf.size())));
    const std::size_t got = read_fully(*encrypted, buf.data(), want);
    if (got != want || got < kRpgmvHeaderSize) {
        err = "RPGMV stream: short read in header";
        return nullptr;
    }
    if (std::memcmp(buf.data(), kRpgmvHeader.data(), kRpgmvHeaderSize) != 0) {
        err = "RPGMV stream: header mismatch";
        return nullptr;
    }
    auto st = std::unique_ptr<RpgmvDecryptStream>(new RpgmvDecryptStream());
    st->head_len_ = got - kRpgmvHeaderSize;
    for (std::size_t i = 0u; i < st->head_len_; ++i) {
        st->head_[i] = static_cast<std::uint8_t>(buf[kRpgmvHeaderSize + i] ^ key.bytes[i]);
    }
    st->size_ = total - static_cast<std::int64_t>(kRpgmvHeaderSize);
    st->pos_ = 0;
    st->src_pos_ = static_cast<std::int64_t>(got);
    st->src_ = std::move(encrypted);
    return st;
}

std::size_t RpgmvDecryptStream::read(void* dst, std::size_t bytes) {
    if (!dst || bytes == 0u || pos_ >= size_) return 0u;
    auto* out = static_cast<std::uint8_t*>(dst);
    std::size_t remaining = static_cast<std::size_t>(
        std::min<std::int64_t>(static_cast<std::int64_t>(bytes), size_ - pos_));
    std::size_t done = 0u;

    // 1. Logical bytes [0, head_len_) come from the cached decrypted head.
    if (pos_ < static_cast<std::int64_t>(head_len_)) {
        const std::size_t off = static_cast<std::size_t>(pos_);
        const std::size_t take = std::min(remaining, head_len_ - off);
        std::memcpy(out, head_.data() + off, take);
        done += take;
        remaining -= take;
        pos_ += static_cast<std::int64_t>(take);
    }
    if (remaining == 0u) return done;

    // 2. Logical bytes >= head_len_ map 1:1 onto underlying offset + 16 (plain payload).
    const std::int64_t want_src = pos_ + static_cast<std::int64_t>(kRpgmvHeaderSize);
    if (src_pos_ != want_src) {
        if (!src_->seek(want_src, SEEK_SET)) {
            src_pos_ = -1;
            return done;
        }
        src_pos_ = want_src;
    }
    const std::size_t got = read_fully(*src_, out + done, remaining);
    src_pos_ += static_cast<std::int64_t>(got);
    pos_ += static_cast<std::int64_t>(got);
    return done + got;
}

bool RpgmvDecryptStream::seek(std::int64_t offset, int whence) {
    std::int64_t base = 0;
    if (whence == SEEK_CUR) {
        base = pos_;
    } else if (whence == SEEK_END) {
        base = size_;
    } else if (whence != SEEK_SET) {
        return false;
    }
    if (offset > 0 && base > std::numeric_limits<std::int64_t>::max() - offset) return false;
    if (offset < 0 && base < std::numeric_limits<std::int64_t>::min() - offset) return false;
    const std::int64_t next = base + offset;
    if (next < 0 || next > size_) return false;
    pos_ = next; // underlying seek is deferred to the next read
    return true;
}

} // namespace winter::vfs
