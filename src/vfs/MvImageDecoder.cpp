#include "vfs/MvImageDecoder.hpp"

#include "vfs/RpgmvVfs.hpp"

#include <algorithm>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <memory>

#include <png.h>
#include <turbojpeg.h>

namespace winter::vfs {

namespace {

inline std::uint16_t rd_be16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
}

inline std::uint32_t rd_be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

bool valid_dims(std::uint64_t w, std::uint64_t h) noexcept {
    if (w == 0u || h == 0u || w > static_cast<std::uint64_t>(kMaxImageDim) ||
        h > static_cast<std::uint64_t>(kMaxImageDim)) {
        return false;
    }
    return w * h * 4u <= kMaxImageBytes;
}

bool is_sof_marker(std::uint8_t m) noexcept {
    return (m >= 0xC0u && m <= 0xC3u) || (m >= 0xC5u && m <= 0xC7u) || (m >= 0xC9u && m <= 0xCBu) ||
           (m >= 0xCDu && m <= 0xCFu);
}

// All libpng state lives on the heap so setjmp/longjmp never clobbers locals and the
// caller's stack frame stays small.
struct PngReadCtx {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0u;
    std::size_t pos = 0u;
    char err[160]{};
    png_structp png = nullptr;
    png_infop info = nullptr;
    std::vector<png_bytep> rows;

    ~PngReadCtx() {
        if (png) png_destroy_read_struct(&png, info ? &info : nullptr, nullptr);
    }
};

struct PngWriteCtx {
    std::vector<std::uint8_t>* out = nullptr;
    char err[160]{};
    png_structp png = nullptr;
    png_infop info = nullptr;
    std::vector<png_bytep> rows;

    ~PngWriteCtx() {
        if (png) png_destroy_write_struct(&png, info ? &info : nullptr);
    }
};

void png_read_mem(png_structp png, png_bytep dst, png_size_t len) {
    auto* ctx = static_cast<PngReadCtx*>(png_get_io_ptr(png));
    if (!ctx || len > ctx->size - ctx->pos) {
        png_error(png, "truncated PNG stream");
        return;
    }
    if (len > 0u) {
        std::memcpy(dst, ctx->data + ctx->pos, len);
        ctx->pos += len;
    }
}

void png_write_mem(png_structp png, png_bytep src, png_size_t len) {
    auto* ctx = static_cast<PngWriteCtx*>(png_get_io_ptr(png));
    if (!ctx || !ctx->out) {
        png_error(png, "null PNG write target");
        return;
    }
    if (len > 0u) ctx->out->insert(ctx->out->end(), src, src + len);
}

void png_flush_noop(png_structp) {}

void png_read_err(png_structp png, png_const_charp msg) {
    if (auto* ctx = static_cast<PngReadCtx*>(png_get_error_ptr(png))) {
        std::snprintf(ctx->err, sizeof(ctx->err), "PNG decode error: %s", msg ? msg : "unknown");
    }
    png_longjmp(png, 1);
}

void png_write_err(png_structp png, png_const_charp msg) {
    if (auto* ctx = static_cast<PngWriteCtx*>(png_get_error_ptr(png))) {
        std::snprintf(ctx->err, sizeof(ctx->err), "PNG encode error: %s", msg ? msg : "unknown");
    }
    png_longjmp(png, 1);
}

void png_warn_noop(png_structp, png_const_charp) {}

bool decode_png_rgba(std::span<const std::uint8_t> bytes, RgbaImage& out, std::string& err) {
    auto ctx = std::make_unique<PngReadCtx>();
    ctx->data = bytes.data();
    ctx->size = bytes.size();
    ctx->png = png_create_read_struct(PNG_LIBPNG_VER_STRING, ctx.get(), &png_read_err, &png_warn_noop);
    if (!ctx->png) {
        err = "png_create_read_struct failed";
        return false;
    }
    ctx->info = png_create_info_struct(ctx->png);
    if (!ctx->info) {
        err = "png_create_info_struct failed";
        return false;
    }
    if (setjmp(png_jmpbuf(ctx->png)) != 0) {
        out = RgbaImage{};
        err = ctx->err[0] ? std::string(ctx->err) : std::string("PNG decode failed");
        return false;
    }
    png_set_read_fn(ctx->png, ctx.get(), &png_read_mem);
    // MV assets carry harmless-but-pedantic chunks (sRGB/iCCP mismatches); never abort on them.
    png_set_benign_errors(ctx->png, 1);
#if defined(PNG_SET_OPTION_SUPPORTED) && defined(PNG_SKIP_sRGB_CHECK_PROFILE)
    png_set_option(ctx->png, PNG_SKIP_sRGB_CHECK_PROFILE, PNG_OPTION_ON);
#endif
    png_read_info(ctx->png, ctx->info);

    const png_uint_32 w = png_get_image_width(ctx->png, ctx->info);
    const png_uint_32 h = png_get_image_height(ctx->png, ctx->info);
    const int color_type = png_get_color_type(ctx->png, ctx->info);
    const int bit_depth = png_get_bit_depth(ctx->png, ctx->info);
    if (!valid_dims(w, h)) {
        err = "PNG dimensions exceed limit";
        return false;
    }
    if (bit_depth == 16) png_set_strip_16(ctx->png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(ctx->png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(ctx->png);
    const bool has_trns = png_get_valid(ctx->png, ctx->info, PNG_INFO_tRNS) != 0;
    if (has_trns) png_set_tRNS_to_alpha(ctx->png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(ctx->png);
    }
    if (!has_trns && (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
                      color_type == PNG_COLOR_TYPE_PALETTE)) {
        png_set_filler(ctx->png, 0xFFu, PNG_FILLER_AFTER);
    }
    const bool guaranteed_opaque =
        !has_trns && (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
                      color_type == PNG_COLOR_TYPE_PALETTE);
    png_set_interlace_handling(ctx->png);
    png_read_update_info(ctx->png, ctx->info);
    if (png_get_rowbytes(ctx->png, ctx->info) != static_cast<png_size_t>(w) * 4u) {
        err = "PNG transform did not yield RGBA8";
        return false;
    }

    const std::size_t row_bytes = static_cast<std::size_t>(w) * 4u;
    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.rgba.resize(row_bytes * static_cast<std::size_t>(h));
    ctx->rows.resize(static_cast<std::size_t>(h));
    for (std::size_t y = 0u; y < static_cast<std::size_t>(h); ++y) {
        ctx->rows[y] = out.rgba.data() + y * row_bytes;
    }
    png_read_image(ctx->png, ctx->rows.data());
    png_read_end(ctx->png, nullptr);

    if (guaranteed_opaque) {
        out.non_empty_bounds = ImageBounds{0, 0, out.width, out.height};
        out.has_non_empty_bounds = true;
    } else {
        int min_x = out.width;
        int min_y = out.height;
        int max_x = -1;
        int max_y = -1;
        const std::uint8_t* base = out.rgba.data();
        for (int y = 0; y < out.height; ++y) {
            const std::uint8_t* row = base + static_cast<std::size_t>(y) * row_bytes;
            int row_first = -1;
            for (int x = 0; x < out.width; ++x) {
                if (row[static_cast<std::size_t>(x) * 4u + 3u] != 0u) {
                    row_first = x;
                    break;
                }
            }
            if (row_first < 0) continue;
            if (y < min_y) min_y = y;
            max_y = y;
            if (row_first < min_x) min_x = row_first;
            for (int x = out.width - 1; x >= row_first; --x) {
                if (row[static_cast<std::size_t>(x) * 4u + 3u] != 0u) {
                    if (x > max_x) max_x = x;
                    break;
                }
            }
        }
        if (max_x >= min_x && max_y >= min_y) {
            out.non_empty_bounds =
                ImageBounds{min_x, min_y, max_x - min_x + 1, max_y - min_y + 1};
            // Bleed neighbor RGB into alpha==0 border pixels to eliminate white linear-filter halos
            // on transparent PNG edges (strictly preserves alpha==0 and all alpha>0 pixels).
            bleed_zero_alpha_rgb(out.rgba.data(), static_cast<std::uint32_t>(out.width),
                                 static_cast<std::uint32_t>(out.height));
        } else {
            out.non_empty_bounds = ImageBounds{};
        }
        out.has_non_empty_bounds = true;
    }
    return true;
}

struct TjHandle {
    tjhandle h = nullptr;
    explicit TjHandle(tjhandle v) : h(v) {}
    ~TjHandle() {
        if (h) tjDestroy(h);
    }
    TjHandle(const TjHandle&) = delete;
    TjHandle& operator=(const TjHandle&) = delete;
};

bool decode_jpeg_rgba(std::span<const std::uint8_t> bytes, RgbaImage& out, std::string& err) {
    TjHandle tj(tjInitDecompress());
    if (!tj.h) {
        err = "tjInitDecompress failed";
        return false;
    }
    int w = 0;
    int h = 0;
    int subsamp = 0;
    int colorspace = 0;
    // libturbojpeg 2.x takes a non-const pointer although it never mutates the input.
    auto* src = const_cast<unsigned char*>(bytes.data());
    if (tjDecompressHeader3(tj.h, src, static_cast<unsigned long>(bytes.size()), &w, &h, &subsamp,
                            &colorspace) != 0) {
        err = std::string("JPEG header error: ") + tjGetErrorStr2(tj.h);
        return false;
    }
    if (w <= 0 || h <= 0 || !valid_dims(static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h))) {
        err = "JPEG dimensions exceed limit";
        return false;
    }
    out.width = w;
    out.height = h;
    out.rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
    if (tjDecompress2(tj.h, src, static_cast<unsigned long>(bytes.size()), out.rgba.data(), w, w * 4, h,
                      TJPF_RGBA, TJFLAG_ACCURATEDCT) != 0) {
        out = RgbaImage{};
        err = std::string("JPEG decode error: ") + tjGetErrorStr2(tj.h);
        return false;
    }
    out.non_empty_bounds = ImageBounds{0, 0, w, h};
    out.has_non_empty_bounds = true;
    return true;
}

bool image_ok_for_encode(const RgbaImage& img) noexcept {
    return img.width > 0 && img.height > 0 &&
           valid_dims(static_cast<std::uint64_t>(img.width), static_cast<std::uint64_t>(img.height)) &&
           img.rgba.size() == static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height) * 4u;
}

constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int b64_value(char c) noexcept {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool iequals_prefix(std::string_view s, std::string_view prefix) noexcept {
    if (s.size() < prefix.size()) return false;
    for (std::size_t i = 0u; i < prefix.size(); ++i) {
        if (ascii_lower(s[i]) != prefix[i]) return false;
    }
    return true;
}

} // namespace

void bleed_zero_alpha_rgb(std::uint8_t* rgba, std::uint32_t w, std::uint32_t h) noexcept {
    if (!rgba || w == 0u || h == 0u || (w == 1u && h == 1u)) return;

    const std::size_t count = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    bool has_transparent = false;
    bool has_opaque = false;
    for (std::size_t i = 0u; i < count; ++i) {
        if (rgba[i * 4u + 3u] == 0u) {
            has_transparent = true;
            if (has_opaque) break;
        } else {
            has_opaque = true;
            if (has_transparent) break;
        }
    }
    if (!has_transparent || !has_opaque) return;

    const std::size_t row_bytes = static_cast<std::size_t>(w) * 4u;

    auto bleed_border_px = [&](std::uint32_t x, std::uint32_t y) noexcept {
        std::uint8_t* dst = rgba + static_cast<std::size_t>(y) * row_bytes +
                            static_cast<std::size_t>(x) * 4u;
        if (dst[3] != 0u) return;
        const std::uint32_t y0 = (y > 0u) ? (y - 1u) : 0u;
        const std::uint32_t y1 = (y + 1u < h) ? (y + 1u) : (h - 1u);
        const std::uint32_t x0 = (x > 0u) ? (x - 1u) : 0u;
        const std::uint32_t x1 = (x + 1u < w) ? (x + 1u) : (w - 1u);
        std::uint32_t sum_r = 0u;
        std::uint32_t sum_g = 0u;
        std::uint32_t sum_b = 0u;
        std::uint32_t sum_a = 0u;
        for (std::uint32_t ny = y0; ny <= y1; ++ny) {
            const std::uint8_t* nrow = rgba + static_cast<std::size_t>(ny) * row_bytes;
            for (std::uint32_t nx = x0; nx <= x1; ++nx) {
                const std::uint8_t* p = nrow + static_cast<std::size_t>(nx) * 4u;
                const std::uint32_t na = p[3];
                if (na != 0u) {
                    sum_r += static_cast<std::uint32_t>(p[0]) * na;
                    sum_g += static_cast<std::uint32_t>(p[1]) * na;
                    sum_b += static_cast<std::uint32_t>(p[2]) * na;
                    sum_a += na;
                }
            }
        }
        if (sum_a != 0u) {
            const std::uint32_t half = sum_a >> 1u;
            dst[0] = static_cast<std::uint8_t>((sum_r + half) / sum_a);
            dst[1] = static_cast<std::uint8_t>((sum_g + half) / sum_a);
            dst[2] = static_cast<std::uint8_t>((sum_b + half) / sum_a);
            // dst[3] stays strictly 0u so in-place pass is 100% order-independent.
        }
    };

    // Top row (y == 0)
    for (std::uint32_t x = 0u; x < w; ++x) {
        bleed_border_px(x, 0u);
    }

    // Interior rows (1 .. h - 2): branch-light unrolled 8-neighbor pass with OR fast-skip.
    for (std::uint32_t y = 1u; y + 1u < h; ++y) {
        const std::uint8_t* prev_row = rgba + static_cast<std::size_t>(y - 1u) * row_bytes;
        std::uint8_t* cur_row = rgba + static_cast<std::size_t>(y) * row_bytes;
        const std::uint8_t* next_row = rgba + static_cast<std::size_t>(y + 1u) * row_bytes;

        bleed_border_px(0u, y);
        for (std::uint32_t x = 1u; x + 1u < w; ++x) {
            const std::size_t cm = static_cast<std::size_t>(x) * 4u;
            std::uint8_t* dst = cur_row + cm;
            if (dst[3] != 0u) continue;

            const std::size_t lm = cm - 4u;
            const std::size_t rm = cm + 4u;
            const std::uint8_t a_any =
                prev_row[lm + 3u] | prev_row[cm + 3u] | prev_row[rm + 3u] |
                cur_row[lm + 3u]  |                     cur_row[rm + 3u]  |
                next_row[lm + 3u] | next_row[cm + 3u] | next_row[rm + 3u];
            if (a_any == 0u) continue;

            std::uint32_t sum_r = 0u;
            std::uint32_t sum_g = 0u;
            std::uint32_t sum_b = 0u;
            std::uint32_t sum_a = 0u;
            auto accum = [&](const std::uint8_t* p) noexcept {
                const std::uint32_t na = p[3];
                sum_r += static_cast<std::uint32_t>(p[0]) * na;
                sum_g += static_cast<std::uint32_t>(p[1]) * na;
                sum_b += static_cast<std::uint32_t>(p[2]) * na;
                sum_a += na;
            };
            accum(prev_row + lm); accum(prev_row + cm); accum(prev_row + rm);
            accum(cur_row  + lm);                       accum(cur_row  + rm);
            accum(next_row + lm); accum(next_row + cm); accum(next_row + rm);

            const std::uint32_t half = sum_a >> 1u;
            dst[0] = static_cast<std::uint8_t>((sum_r + half) / sum_a);
            dst[1] = static_cast<std::uint8_t>((sum_g + half) / sum_a);
            dst[2] = static_cast<std::uint8_t>((sum_b + half) / sum_a);
        }
        if (w > 1u) {
            bleed_border_px(w - 1u, y);
        }
    }

    // Bottom row (y == h - 1, if distinct from row 0)
    if (h > 1u) {
        const std::uint32_t last_y = h - 1u;
        for (std::uint32_t x = 0u; x < w; ++x) {
            bleed_border_px(x, last_y);
        }
    }
}

ImageFormat sniff_image_format(std::span<const std::uint8_t> b) noexcept {
    static constexpr std::uint8_t kSig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    if (b.size() >= 8u && std::memcmp(b.data(), kSig, 8u) == 0) return ImageFormat::Png;
    if (b.size() >= 3u && b[0] == 0xFFu && b[1] == 0xD8u && b[2] == 0xFFu) return ImageFormat::Jpeg;
    return ImageFormat::Unknown;
}

bool probe_image_dimensions(std::span<const std::uint8_t> bytes, int& out_w, int& out_h) noexcept {
    out_w = 0;
    out_h = 0;
    const ImageFormat fmt = sniff_image_format(bytes);
    if (fmt == ImageFormat::Png) {
        // IHDR must immediately follow the signature: len(4) "IHDR"(4) w(4) h(4).
        if (bytes.size() < 24u || std::memcmp(bytes.data() + 12u, "IHDR", 4u) != 0) return false;
        const std::uint32_t w = rd_be32(bytes.data() + 16u);
        const std::uint32_t h = rd_be32(bytes.data() + 20u);
        if (w == 0u || h == 0u || w > static_cast<std::uint32_t>(kMaxImageDim) ||
            h > static_cast<std::uint32_t>(kMaxImageDim)) {
            return false;
        }
        out_w = static_cast<int>(w);
        out_h = static_cast<int>(h);
        return true;
    }
    if (fmt == ImageFormat::Jpeg) {
        std::size_t i = 2u;
        while (i + 4u <= bytes.size() && bytes[i] == 0xFFu) {
            while (i < bytes.size() && bytes[i] == 0xFFu) ++i;
            if (i >= bytes.size()) return false;
            const std::uint8_t m = bytes[i++];
            if (m == 0xD8u || m == 0x01u || (m >= 0xD0u && m <= 0xD7u)) continue;
            if (m == 0xD9u || m == 0xDAu) return false;
            if (i + 2u > bytes.size()) return false;
            const std::size_t seg_len = rd_be16(bytes.data() + i);
            if (seg_len < 2u || seg_len > bytes.size() - i) return false;
            if (is_sof_marker(m)) {
                if (seg_len < 7u) return false;
                const int h = static_cast<int>(rd_be16(bytes.data() + i + 3u));
                const int w = static_cast<int>(rd_be16(bytes.data() + i + 5u));
                if (w <= 0 || h <= 0 || w > kMaxImageDim || h > kMaxImageDim) return false;
                out_w = w;
                out_h = h;
                return true;
            }
            i += seg_len;
        }
    }
    return false;
}

bool decode_image_rgba(std::span<const std::uint8_t> bytes, RgbaImage& out, std::string& err) {
    out = RgbaImage{};
    err.clear();
    switch (sniff_image_format(bytes)) {
    case ImageFormat::Png:
        return decode_png_rgba(bytes, out, err);
    case ImageFormat::Jpeg:
        return decode_jpeg_rgba(bytes, out, err);
    default:
        err = "unsupported image format (expected PNG or JPEG)";
        return false;
    }
}

bool decode_rpgmvp_rgba(std::span<const std::uint8_t> encrypted, const RpgmvKey& key, RgbaImage& out,
                        std::string& err) {
    out = RgbaImage{};
    std::vector<std::uint8_t> plain;
    if (!decrypt_rpgmv(encrypted, key, plain, err)) return false;
    return decode_image_rgba(plain, out, err);
}

bool load_image_from_vfs(const RpgmvVfs& vfs, std::string_view virtual_path, RgbaImage& out,
                         std::string& err) {
    out = RgbaImage{};
    std::vector<std::uint8_t> bytes;
    if (!vfs.read_file(virtual_path, bytes, err)) return false;
    if (!decode_image_rgba(bytes, out, err)) {
        err += " [" + std::string(virtual_path) + "]";
        return false;
    }
    return true;
}

std::string base64_encode(std::span<const std::uint8_t> bytes) {
    std::string out;
    out.reserve(((bytes.size() + 2u) / 3u) * 4u);
    std::size_t i = 0u;
    for (; i + 3u <= bytes.size(); i += 3u) {
        const std::uint32_t v = (static_cast<std::uint32_t>(bytes[i]) << 16) |
                                (static_cast<std::uint32_t>(bytes[i + 1u]) << 8) | bytes[i + 2u];
        out.push_back(kB64[(v >> 18) & 63u]);
        out.push_back(kB64[(v >> 12) & 63u]);
        out.push_back(kB64[(v >> 6) & 63u]);
        out.push_back(kB64[v & 63u]);
    }
    const std::size_t rem = bytes.size() - i;
    if (rem == 1u) {
        const std::uint32_t v = static_cast<std::uint32_t>(bytes[i]) << 16;
        out.push_back(kB64[(v >> 18) & 63u]);
        out.push_back(kB64[(v >> 12) & 63u]);
        out.append("==");
    } else if (rem == 2u) {
        const std::uint32_t v =
            (static_cast<std::uint32_t>(bytes[i]) << 16) | (static_cast<std::uint32_t>(bytes[i + 1u]) << 8);
        out.push_back(kB64[(v >> 18) & 63u]);
        out.push_back(kB64[(v >> 12) & 63u]);
        out.push_back(kB64[(v >> 6) & 63u]);
        out.push_back('=');
    }
    return out;
}

bool base64_decode(std::string_view text, std::vector<std::uint8_t>& out) {
    out.clear();
    out.reserve((text.size() / 4u) * 3u + 3u);
    std::uint32_t acc = 0u;
    int bits = 0;
    bool seen_pad = false;
    std::size_t pad = 0u;
    std::size_t sextets = 0u;
    for (char c : text) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') {
            seen_pad = true;
            ++pad;
            if (pad > 2u) return false;
            continue;
        }
        if (seen_pad) return false; // data after padding
        const int v = b64_value(c);
        if (v < 0) return false;
        ++sextets;
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((acc >> bits) & 0xFFu));
        }
    }
    if (sextets % 4u == 1u) return false; // impossible length
    if (seen_pad && ((sextets + pad) % 4u) != 0u) return false;
    return true;
}

bool decode_data_url_bytes(std::string_view url, std::string& out_mime, std::vector<std::uint8_t>& out_bytes,
                           std::string& err) {
    out_mime.clear();
    out_bytes.clear();
    if (!iequals_prefix(url, "data:")) {
        err = "not a data: URL";
        return false;
    }
    const std::size_t comma = url.find(',');
    if (comma == std::string_view::npos) {
        err = "data: URL without ','";
        return false;
    }
    std::string_view meta = url.substr(5u, comma - 5u);
    const std::string_view payload = url.substr(comma + 1u);
    bool is_b64 = false;
    if (meta.size() >= 7u && iequals_prefix(meta.substr(meta.size() - 7u), ";base64")) {
        is_b64 = true;
        meta.remove_suffix(7u);
    }
    const std::size_t semi = meta.find(';');
    for (char c : meta.substr(0u, semi)) out_mime.push_back(ascii_lower(c));
    if (!is_b64) {
        err = "only base64 data: URLs are supported";
        return false;
    }
    if (!base64_decode(payload, out_bytes)) {
        err = "invalid base64 payload in data: URL";
        out_bytes.clear();
        return false;
    }
    return true;
}

bool decode_data_url(std::string_view data_url, RgbaImage& out, std::string& err) {
    out = RgbaImage{};
    std::string mime;
    std::vector<std::uint8_t> bytes;
    if (!decode_data_url_bytes(data_url, mime, bytes, err)) return false;
    if (mime != "image/png" && mime != "image/jpeg" && mime != "image/jpg") {
        err = "unsupported data: URL MIME type: " + mime;
        return false;
    }
    return decode_image_rgba(bytes, out, err);
}

bool encode_png_bytes(const RgbaImage& img, std::vector<std::uint8_t>& out, std::string& err) {
    out.clear();
    err.clear();
    if (!image_ok_for_encode(img)) {
        err = "invalid RGBA image for PNG encode";
        return false;
    }
    auto ctx = std::make_unique<PngWriteCtx>();
    ctx->out = &out;
    ctx->png = png_create_write_struct(PNG_LIBPNG_VER_STRING, ctx.get(), &png_write_err, &png_warn_noop);
    if (!ctx->png) {
        err = "png_create_write_struct failed";
        return false;
    }
    ctx->info = png_create_info_struct(ctx->png);
    if (!ctx->info) {
        err = "png_create_info_struct failed";
        return false;
    }
    const std::size_t row_bytes = static_cast<std::size_t>(img.width) * 4u;
    ctx->rows.resize(static_cast<std::size_t>(img.height));
    for (int y = 0; y < img.height; ++y) {
        ctx->rows[static_cast<std::size_t>(y)] =
            const_cast<png_bytep>(img.rgba.data() + static_cast<std::size_t>(y) * row_bytes);
    }
    out.reserve(row_bytes * static_cast<std::size_t>(img.height) / 2u + 1024u);
    if (setjmp(png_jmpbuf(ctx->png)) != 0) {
        out.clear();
        err = ctx->err[0] ? std::string(ctx->err) : std::string("PNG encode failed");
        return false;
    }
    png_set_write_fn(ctx->png, ctx.get(), &png_write_mem, &png_flush_noop);
    png_set_compression_level(ctx->png, 3);
    png_set_IHDR(ctx->png, ctx->info, static_cast<png_uint_32>(img.width), static_cast<png_uint_32>(img.height),
                 8, PNG_COLOR_TYPE_RGB_ALPHA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(ctx->png, ctx->info);
    png_write_image(ctx->png, ctx->rows.data());
    png_write_end(ctx->png, nullptr);
    return true;
}

bool encode_jpeg_bytes(const RgbaImage& img, int quality, std::vector<std::uint8_t>& out, std::string& err) {
    out.clear();
    err.clear();
    if (!image_ok_for_encode(img)) {
        err = "invalid RGBA image for JPEG encode";
        return false;
    }
    // Canvas JPEG export composites transparent pixels over opaque black.
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height) * 3u);
    const std::size_t px = static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height);
    for (std::size_t i = 0u; i < px; ++i) {
        const std::uint32_t a = img.rgba[i * 4u + 3u];
        for (std::size_t c = 0u; c < 3u; ++c) {
            rgb[i * 3u + c] = static_cast<std::uint8_t>((img.rgba[i * 4u + c] * a + 127u) / 255u);
        }
    }
    TjHandle tj(tjInitCompress());
    if (!tj.h) {
        err = "tjInitCompress failed";
        return false;
    }
    unsigned char* jpeg_buf = nullptr;
    unsigned long jpeg_size = 0u;
    const int q = std::clamp(quality, 1, 100);
    const int rc = tjCompress2(tj.h, rgb.data(), img.width, img.width * 3, img.height, TJPF_RGB, &jpeg_buf,
                               &jpeg_size, TJSAMP_420, q, TJFLAG_ACCURATEDCT);
    if (rc != 0 || !jpeg_buf || jpeg_size == 0u) {
        if (jpeg_buf) tjFree(jpeg_buf);
        err = std::string("JPEG encode error: ") + tjGetErrorStr2(tj.h);
        return false;
    }
    out.assign(jpeg_buf, jpeg_buf + jpeg_size);
    tjFree(jpeg_buf);
    return true;
}

bool encode_png_data_url(const RgbaImage& img, std::string& out, std::string& err) {
    out.clear();
    std::vector<std::uint8_t> bytes;
    if (!encode_png_bytes(img, bytes, err)) return false;
    out = "data:image/png;base64,";
    out += base64_encode(bytes);
    return true;
}

bool encode_jpeg_data_url(const RgbaImage& img, int quality, std::string& out, std::string& err) {
    out.clear();
    std::vector<std::uint8_t> bytes;
    if (!encode_jpeg_bytes(img, quality, bytes, err)) return false;
    out = "data:image/jpeg;base64,";
    out += base64_encode(bytes);
    return true;
}

} // namespace winter::vfs
