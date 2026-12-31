#pragma once

#include "audio/AudioDecoder.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace winter::vfs {

// RPG Maker MV 1.6.x resource encryption (`Decrypter` in rpg_core.js):
//   file  = 16-byte fixed header "RPGMV\0\0\0" + "\0\x03\x01" + "\0\0\0\0\0"
//         + payload where only the FIRST 16 payload bytes are XOR'ed with the 16-byte key
//           parsed from `data/System.json` "encryptionKey" (32 hex chars).
//   `.rpgmvp` = PNG, `.rpgmvo` = Ogg Vorbis, `.rpgmvm` = video (unused by this game).
inline constexpr std::size_t kRpgmvHeaderSize = 16u;
inline constexpr std::size_t kRpgmvKeySize = 16u;
inline constexpr std::array<std::uint8_t, kRpgmvHeaderSize> kRpgmvHeader = {
    0x52u, 0x50u, 0x47u, 0x4Du, 0x56u, 0x00u, 0x00u, 0x00u,
    0x00u, 0x03u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
};

struct RpgmvKey {
    std::array<std::uint8_t, kRpgmvKeySize> bytes{};
    bool valid = false;

    [[nodiscard]] std::string to_hex() const;
    [[nodiscard]] bool operator==(const RpgmvKey& other) const = default;
};

// Parses exactly 32 hex digits (case-insensitive) into a key. Rejects any other length/char.
[[nodiscard]] bool parse_encryption_key_hex(std::string_view hex, RpgmvKey& out) noexcept;

// Parses the UTF-8 text of `data/System.json` and extracts "encryptionKey".
// Fails (with `err`) when the JSON is invalid, the key is missing, or malformed.
[[nodiscard]] bool parse_system_json_key(std::string_view system_json_text, RpgmvKey& out,
                                         std::string& err);

// True when `bytes` begins with the full 16-byte RPGMV header.
[[nodiscard]] bool has_rpgmv_header(std::span<const std::uint8_t> bytes) noexcept;

// True for `.rpgmvp` / `.rpgmvo` / `.rpgmvm` (ASCII case-insensitive) path suffixes.
[[nodiscard]] bool is_rpgmv_encrypted_path(std::string_view path) noexcept;

// Whole-buffer decrypt: validates header (>= 16 bytes, exact header match), strips it and
// XORs the first min(16, payload) bytes. Files with a header but an empty payload decode to {}.
[[nodiscard]] bool decrypt_rpgmv(std::span<const std::uint8_t> encrypted, const RpgmvKey& key,
                                 std::vector<std::uint8_t>& out, std::string& err);

// Inverse operation (tools / unit tests): header + XOR'ed first 16 payload bytes.
[[nodiscard]] bool encrypt_rpgmv(std::span<const std::uint8_t> plain, const RpgmvKey& key,
                                 std::vector<std::uint8_t>& out, std::string& err);

// Seekable in-memory stream (owns its bytes).
[[nodiscard]] std::unique_ptr<audio::IByteStream> make_memory_stream(std::vector<std::uint8_t> bytes);

// Seekable read-only host file stream (`romfs:/`, `sdmc:/` or host path); never buffers the
// whole file. Returns nullptr with `err` set when the file cannot be opened.
[[nodiscard]] std::unique_ptr<audio::IByteStream> open_file_stream(const std::string& path,
                                                                   std::string& err);

// Zero-copy on-the-fly decrypting view over an encrypted RPGMV stream.
// Logical offsets [0, 16) are served from a cached XOR-decrypted copy of underlying bytes
// [16, 32); logical offsets >= 16 read the underlying stream directly at +16.
// `size()` == underlying size - 16. Full SEEK_SET / SEEK_CUR / SEEK_END semantics; seeking
// outside [0, size()] fails and leaves the position unchanged.
class RpgmvDecryptStream final : public audio::IByteStream {
public:
    // Validates the header of `encrypted` (rewinds it first). Returns nullptr + `err` when the
    // source is null, shorter than the header, or carries a foreign header.
    static std::unique_ptr<RpgmvDecryptStream> open(std::unique_ptr<audio::IByteStream> encrypted,
                                                    const RpgmvKey& key, std::string& err);

    ~RpgmvDecryptStream() override = default;
    RpgmvDecryptStream(const RpgmvDecryptStream&) = delete;
    RpgmvDecryptStream& operator=(const RpgmvDecryptStream&) = delete;

    std::size_t read(void* dst, std::size_t bytes) override;
    bool seek(std::int64_t offset, int whence) override;
    std::int64_t tell() const override { return pos_; }
    std::int64_t size() const override { return size_; }

private:
    RpgmvDecryptStream() = default;

    std::unique_ptr<audio::IByteStream> src_;
    std::array<std::uint8_t, kRpgmvKeySize> head_{}; // decrypted logical bytes [0, head_len_)
    std::size_t head_len_ = 0u;
    std::int64_t size_ = 0;
    std::int64_t pos_ = 0;
    std::int64_t src_pos_ = -1; // cached underlying position (-1 = unknown)
};

} // namespace winter::vfs
