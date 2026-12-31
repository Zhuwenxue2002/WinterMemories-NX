#pragma once

#include "platform/SharedFontService.hpp"
#include "rhi/Deko3dBackend.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace winter::rhi {

// Multi-page DkFence-safe LRU FreeType CJK Font Atlas:
// - Safely unpacks FT_PIXEL_MODE_MONO (1-bit MSB-first, e.g. embedded EBLC/EBDT strikes),
//   FT_PIXEL_MODE_GRAY, GRAY2, GRAY4, BGRA, and negative-pitch bitmaps with ZERO over-reads.
// - Aligns glyph baselines using real `face->size->metrics.ascender >> 6`.
// - Avoids evicting pages used in the current frame; relies on Deko3dBackend's deferred
//   mid-frame destroy so same-frame draw commands never lose their texture handle.
class FontAtlas {
public:
    static constexpr int kPageDim = 1024;
    static constexpr std::size_t kMaxPages = 4u;

    struct GlyphMetrics {
        float width = 0.0f;
        float height = 0.0f;
        float bearing_x = 0.0f;
        float bearing_y = 0.0f;
        float advance = 0.0f;
        float ascender = 0.0f;
        unsigned char pixel_mode = 0u;
    };

    FontAtlas() = default;
    ~FontAtlas();

    FontAtlas(const FontAtlas&) = delete;
    FontAtlas& operator=(const FontAtlas&) = delete;

    bool init(Deko3dBackend& gpu, std::span<const platform::FontFaceSpan> font_chain);
    // Optional dedicated NintendoExt face prioritized for PUA button icons (U+E000..U+E1FF).
    bool set_nintendo_ext_font(platform::FontFaceSpan ext_face);
    void shutdown(Deko3dBackend* gpu);

    // Pure bitmap unpacker exposed for deterministic unit & ASan testing (MONO / GRAY / negative pitch).
    static bool unpack_bitmap_to_r8(unsigned int width, unsigned int rows, int pitch,
                                    unsigned char pixel_mode, unsigned short num_grays,
                                    const std::uint8_t* buffer, std::vector<std::uint8_t>& out_r8);

    // Resolves and caches a glyph, optionally returning its metrics & FreeType pixel mode.
    bool probe_glyph(Deko3dBackend& gpu, std::uint32_t codepoint, int pixel_size,
                     GlyphMetrics& out_metrics);

    float measure_width(Deko3dBackend& gpu, std::string_view utf8_text, int pixel_size);

    float draw_text(Deko3dBackend& gpu, std::string_view utf8_text, float x, float y,
                    int pixel_size, Color4 color, float max_width = 0.0f,
                    bool drop_shadow = false, bool outline = false);

    float draw_codepoint(Deko3dBackend& gpu, std::uint32_t cp, float x, float y,
                         int pixel_size, Color4 color, bool drop_shadow = false,
                         bool outline = false);

    std::size_t cached_glyph_count() const noexcept { return glyphs_.size(); }
    std::size_t active_page_count() const noexcept;

private:
    struct GlyphEntry {
        std::uint8_t page_idx = 0u;
        RectF uv{};
        float width = 0.0f;
        float height = 0.0f;
        float bearing_x = 0.0f;
        float bearing_y = 0.0f;
        float advance = 0.0f;
        float ascender = 0.0f;
        unsigned char pixel_mode = 0u;
    };

    struct AtlasPage {
        TextureHandle tex = 0u;
        int cursor_x = 2;
        int cursor_y = 2;
        int row_h = 0;
        std::uint64_t last_used_seq = 0u;
        std::uint64_t last_used_frame = 0u;
    };

    const GlyphEntry* resolve_glyph(Deko3dBackend& gpu, std::uint32_t codepoint, int pixel_size);
    int allocate_rect(Deko3dBackend& gpu, int w, int h, int& out_x, int& out_y);

    FT_Library ft_lib_ = nullptr;
    std::vector<FT_Face> faces_;
    FT_Face nintendo_ext_face_ = nullptr;
    std::array<AtlasPage, kMaxPages> pages_{};
    std::unordered_map<std::uint64_t, GlyphEntry> glyphs_;
    std::uint64_t use_counter_ = 1u;
};

} // namespace winter::rhi
