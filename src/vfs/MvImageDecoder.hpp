#pragma once

#include "vfs/RpgmvCrypto.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace winter::vfs {

class RpgmvVfs;

// Tight bounding box of pixels with alpha > 0 inside an RgbaImage.
struct ImageBounds {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    [[nodiscard]] bool empty() const noexcept { return w <= 0 || h <= 0; }
};

// Tightly packed straight (non-premultiplied) RGBA8, row-major, stride = width * 4.
struct RgbaImage {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba;
    ImageBounds non_empty_bounds{};
    bool has_non_empty_bounds = false;

    [[nodiscard]] bool empty() const noexcept { return width <= 0 || height <= 0 || rgba.empty(); }
    [[nodiscard]] std::size_t byte_size() const noexcept { return rgba.size(); }
};

enum class ImageFormat : std::uint8_t { Unknown = 0, Png = 1, Jpeg = 2 };

inline constexpr int kMaxImageDim = 16384;
inline constexpr std::uint64_t kMaxImageBytes = 256ULL * 1024ULL * 1024ULL;

[[nodiscard]] ImageFormat sniff_image_format(std::span<const std::uint8_t> bytes) noexcept;

// Header-only dimension probe (PNG IHDR / JPEG SOFn); no pixel decode.
[[nodiscard]] bool probe_image_dimensions(std::span<const std::uint8_t> bytes, int& out_w,
                                          int& out_h) noexcept;

// Eliminates pure-white (255,255,255,0) linear-filter halos on transparent PNG borders:
// 1-pass in-place 8-neighbor alpha-weighted RGB bleed into alpha==0 pixels bordering alpha>0 art.
// Fast-skips completely opaque or completely transparent images; strictly preserves alpha==0
// and leaves all alpha>0 pixels untouched (order-independent, zero heap allocations).
void bleed_zero_alpha_rgb(std::uint8_t* rgba, std::uint32_t w, std::uint32_t h) noexcept;

// PNG (all color types / bit depths: palette + tRNS, gray 1/2/4/8/16, RGB, RGBA, 16-bit,
// interlaced) or baseline/progressive JPEG -> RGBA8.
[[nodiscard]] bool decode_image_rgba(std::span<const std::uint8_t> bytes, RgbaImage& out, std::string& err);

// `.rpgmvp` bytes (RPGMV header + XOR'ed PNG) -> RGBA8.
[[nodiscard]] bool decode_rpgmvp_rgba(std::span<const std::uint8_t> encrypted, const RpgmvKey& key,
                                      RgbaImage& out, std::string& err);

// Loads `virtual_path` through the VFS (extension fallback + transparent decryption) and decodes.
[[nodiscard]] bool load_image_from_vfs(const RpgmvVfs& vfs, std::string_view virtual_path,
                                       RgbaImage& out, std::string& err);

// RFC 4648 Base64 (standard alphabet, '=' padding). Decoding skips ASCII whitespace and
// accepts missing trailing padding; any other foreign character fails.
[[nodiscard]] std::string base64_encode(std::span<const std::uint8_t> bytes);
[[nodiscard]] bool base64_decode(std::string_view text, std::vector<std::uint8_t>& out);

// `data:image/png;base64,...` / `data:image/jpeg;base64,...` (as produced by
// `HTMLCanvasElement.toDataURL` and stored by `sai_Scenefile` in `info.snapUrl`) -> raw bytes.
[[nodiscard]] bool decode_data_url_bytes(std::string_view data_url, std::string& out_mime,
                                         std::vector<std::uint8_t>& out_bytes, std::string& err);
[[nodiscard]] bool decode_data_url(std::string_view data_url, RgbaImage& out, std::string& err);

// Encoders. PNG = 8-bit RGBA, zlib level 3. JPEG = baseline SOF0, 4:2:0, alpha dropped
// (browser canvas semantics: composited over opaque black), quality clamped to [1, 100].
[[nodiscard]] bool encode_png_bytes(const RgbaImage& img, std::vector<std::uint8_t>& out, std::string& err);
[[nodiscard]] bool encode_jpeg_bytes(const RgbaImage& img, int quality, std::vector<std::uint8_t>& out,
                                     std::string& err);
// Canvas `toDataURL('image/png')` / `toDataURL('image/jpeg', q)` equivalents
// (browser default JPEG quality 0.92 -> 92).
[[nodiscard]] bool encode_png_data_url(const RgbaImage& img, std::string& out, std::string& err);
[[nodiscard]] bool encode_jpeg_data_url(const RgbaImage& img, int quality, std::string& out,
                                        std::string& err);

} // namespace winter::vfs
