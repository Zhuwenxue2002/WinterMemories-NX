#include "rhi/FontAtlas.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace winter::rhi {

namespace {

inline constexpr std::uint64_t make_glyph_key(std::uint32_t cp, int px_size) noexcept {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(px_size) & 0xFFFFu) << 32) |
           static_cast<std::uint64_t>(cp);
}

std::uint32_t next_utf8_codepoint(std::string_view s, std::size_t& idx) noexcept {
    if (idx >= s.size()) return 0u;
    const unsigned char b0 = static_cast<unsigned char>(s[idx++]);
    if (b0 < 0x80u) return b0;

    if ((b0 & 0xE0u) == 0xC0u && idx < s.size()) {
        const unsigned char b1 = static_cast<unsigned char>(s[idx]);
        if ((b1 & 0xC0u) == 0x80u) {
            ++idx;
            const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x1Fu) << 6) |
                                     static_cast<std::uint32_t>(b1 & 0x3Fu);
            return (cp >= 0x80u) ? cp : 0xFFFDu;
        }
    } else if ((b0 & 0xF0u) == 0xE0u && idx + 1u < s.size()) {
        const unsigned char b1 = static_cast<unsigned char>(s[idx]);
        const unsigned char b2 = static_cast<unsigned char>(s[idx + 1u]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            idx += 2u;
            const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x0Fu) << 12) |
                                     (static_cast<std::uint32_t>(b1 & 0x3Fu) << 6) |
                                     static_cast<std::uint32_t>(b2 & 0x3Fu);
            return (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) ? cp : 0xFFFDu;
        }
    } else if ((b0 & 0xF8u) == 0xF0u && idx + 2u < s.size()) {
        const unsigned char b1 = static_cast<unsigned char>(s[idx]);
        const unsigned char b2 = static_cast<unsigned char>(s[idx + 1u]);
        const unsigned char b3 = static_cast<unsigned char>(s[idx + 2u]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            idx += 3u;
            const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x07u) << 18) |
                                     (static_cast<std::uint32_t>(b1 & 0x3Fu) << 12) |
                                     (static_cast<std::uint32_t>(b2 & 0x3Fu) << 6) |
                                     static_cast<std::uint32_t>(b3 & 0x3Fu);
            return (cp >= 0x10000u && cp <= 0x10FFFFu) ? cp : 0xFFFDu;
        }
    }
    return 0xFFFDu;
}

} // namespace

FontAtlas::~FontAtlas() {
    shutdown(nullptr);
}

bool FontAtlas::init(Deko3dBackend& gpu, std::span<const platform::FontFaceSpan> font_chain) {
    shutdown(&gpu);
    if (FT_Init_FreeType(&ft_lib_) != 0) {
        ft_lib_ = nullptr;
        return false;
    }

    for (const auto& sp : font_chain) {
        if (!sp.data || sp.size == 0u) continue;
        FT_Face face = nullptr;
        if (FT_New_Memory_Face(ft_lib_, sp.data, static_cast<FT_Long>(sp.size), 0, &face) == 0 && face) {
            (void)FT_Select_Charmap(face, FT_ENCODING_UNICODE);
            faces_.push_back(face);
        }
    }

    if (faces_.empty()) {
        shutdown(&gpu);
        return false;
    }

    pages_[0].tex = gpu.create_texture(kPageDim, kPageDim, TextureFormat::R8, nullptr,
                                       /*dynamic_lru=*/false);
    pages_[0].cursor_x = 2;
    pages_[0].cursor_y = 2;
    pages_[0].row_h = 0;
    pages_[0].last_used_seq = ++use_counter_;
    pages_[0].last_used_frame = gpu.frame_index();
    return pages_[0].tex != 0u;
}

bool FontAtlas::set_nintendo_ext_font(platform::FontFaceSpan ext_face) {
    if (!ft_lib_ || !ext_face.data || ext_face.size == 0u) {
        return false;
    }
    FT_Face face = nullptr;
    if (FT_New_Memory_Face(ft_lib_, ext_face.data, static_cast<FT_Long>(ext_face.size), 0, &face) != 0 ||
        !face) {
        return false;
    }
    (void)FT_Select_Charmap(face, FT_ENCODING_UNICODE);
    if (nintendo_ext_face_) {
        FT_Done_Face(nintendo_ext_face_);
    }
    nintendo_ext_face_ = face;
    // Purge any cached PUA button glyphs so subsequent draws pick NintendoExt cleanly.
    std::erase_if(glyphs_, [](const auto& kv) {
        const std::uint32_t cp = static_cast<std::uint32_t>(kv.first & 0xFFFFFFFFu);
        return cp >= 0xE000u && cp <= 0xE1FFu;
    });
    return true;
}

void FontAtlas::shutdown(Deko3dBackend* gpu) {
    glyphs_.clear();
    for (AtlasPage& p : pages_) {
        if (gpu && p.tex != 0u) {
            gpu->destroy_texture(p.tex);
        }
        p = AtlasPage{};
    }
    if (nintendo_ext_face_) {
        FT_Done_Face(nintendo_ext_face_);
        nintendo_ext_face_ = nullptr;
    }
    for (FT_Face f : faces_) {
        if (f) FT_Done_Face(f);
    }
    faces_.clear();
    if (ft_lib_) {
        FT_Done_FreeType(ft_lib_);
        ft_lib_ = nullptr;
    }
}

std::size_t FontAtlas::active_page_count() const noexcept {
    std::size_t n = 0u;
    for (const AtlasPage& p : pages_) {
        if (p.tex != 0u) ++n;
    }
    return n;
}

bool FontAtlas::unpack_bitmap_to_r8(unsigned int width, unsigned int rows, int pitch,
                                    unsigned char pixel_mode, unsigned short num_grays,
                                    const std::uint8_t* buffer, std::vector<std::uint8_t>& out_r8) {
    out_r8.clear();
    if (width == 0u || rows == 0u || !buffer) {
        return false;
    }
    if (pitch == 0) {
        return false;
    }

    const std::size_t abs_pitch = (pitch > 0)
        ? static_cast<std::size_t>(pitch)
        : static_cast<std::size_t>(-static_cast<std::int64_t>(pitch));
    const std::size_t w = static_cast<std::size_t>(width);
    const std::size_t h = static_cast<std::size_t>(rows);

    // Validate minimum source row stride before reading ANY bytes!
    std::size_t min_src_row_bytes = 0u;
    switch (pixel_mode) {
    case FT_PIXEL_MODE_MONO:
        min_src_row_bytes = (w + 7u) / 8u;
        break;
    case FT_PIXEL_MODE_GRAY2:
        min_src_row_bytes = (w + 3u) / 4u;
        break;
    case FT_PIXEL_MODE_GRAY4:
        min_src_row_bytes = (w + 1u) / 2u;
        break;
    case FT_PIXEL_MODE_GRAY:
        min_src_row_bytes = w;
        break;
    case FT_PIXEL_MODE_BGRA:
        min_src_row_bytes = w * 4u;
        break;
    default:
        return false;
    }
    if (abs_pitch < min_src_row_bytes) {
        return false;
    }

    out_r8.assign(w * h, 0u);

    // FreeType convention:
    // - pitch > 0: down flow, row 0 is at buffer[0], row r is at buffer + r * abs_pitch.
    // - pitch < 0: up flow, buffer[0] is the bottom row (h - 1), top row 0 is at buffer + (h - 1) * abs_pitch.
    for (std::size_t r = 0u; r < h; ++r) {
        const std::size_t src_row_idx = (pitch > 0) ? r : (h - 1u - r);
        const std::uint8_t* srow = buffer + src_row_idx * abs_pitch;
        std::uint8_t* drow = out_r8.data() + r * w;

        if (pixel_mode == FT_PIXEL_MODE_MONO) {
            // 1-bit MSB-first monochrome bitmap -> 0 or 255 R8 coverage
            for (std::size_t x = 0u; x < w; ++x) {
                const std::uint8_t byte = srow[x >> 3u];
                const std::uint8_t mask = static_cast<std::uint8_t>(0x80u >> (x & 7u));
                drow[x] = (byte & mask) ? 255u : 0u;
            }
        } else if (pixel_mode == FT_PIXEL_MODE_GRAY) {
            if (num_grays == 0u || num_grays == 256u) {
                std::memcpy(drow, srow, w);
            } else {
                const unsigned int max_g = (num_grays > 1u) ? static_cast<unsigned int>(num_grays - 1u) : 1u;
                for (std::size_t x = 0u; x < w; ++x) {
                    const unsigned int v = std::min<unsigned int>(srow[x], max_g);
                    drow[x] = static_cast<std::uint8_t>((v * 255u + max_g / 2u) / max_g);
                }
            }
        } else if (pixel_mode == FT_PIXEL_MODE_GRAY2) {
            for (std::size_t x = 0u; x < w; ++x) {
                const std::uint8_t byte = srow[x >> 2u];
                const unsigned int shift = static_cast<unsigned int>(6u - 2u * (x & 3u));
                const unsigned int v = (byte >> shift) & 0x03u;
                drow[x] = static_cast<std::uint8_t>(v * 85u);
            }
        } else if (pixel_mode == FT_PIXEL_MODE_GRAY4) {
            for (std::size_t x = 0u; x < w; ++x) {
                const std::uint8_t byte = srow[x >> 1u];
                const unsigned int v = ((x & 1u) == 0u) ? ((byte >> 4u) & 0x0Fu) : (byte & 0x0Fu);
                drow[x] = static_cast<std::uint8_t>(v * 17u);
            }
        } else if (pixel_mode == FT_PIXEL_MODE_BGRA) {
            for (std::size_t x = 0u; x < w; ++x) {
                drow[x] = srow[x * 4u + 3u];
            }
        }
    }
    return true;
}

int FontAtlas::allocate_rect(Deko3dBackend& gpu, int w, int h, int& out_x, int& out_y) {
    const int pad_w = w + 2;
    const int pad_h = h + 2;
    const std::uint64_t cur_frame = gpu.frame_index();

    // 1. Try existing active pages
    for (std::size_t i = 0u; i < kMaxPages; ++i) {
        AtlasPage& p = pages_[i];
        if (p.tex == 0u) continue;
        if (p.cursor_x + pad_w > kPageDim) {
            p.cursor_x = 2;
            p.cursor_y += p.row_h + 2;
            p.row_h = 0;
        }
        if (p.cursor_y + pad_h <= kPageDim) {
            out_x = p.cursor_x;
            out_y = p.cursor_y;
            p.cursor_x += pad_w;
            p.row_h = std::max(p.row_h, h);
            p.last_used_seq = ++use_counter_;
            p.last_used_frame = cur_frame;
            return static_cast<int>(i);
        }
    }

    // 2. Allocate a fresh unused page slot
    for (std::size_t i = 0u; i < kMaxPages; ++i) {
        AtlasPage& p = pages_[i];
        if (p.tex == 0u) {
            p.tex = gpu.create_texture(kPageDim, kPageDim, TextureFormat::R8, nullptr,
                                       /*dynamic_lru=*/false);
            if (p.tex == 0u) return -1;
            p.cursor_x = 2 + pad_w;
            p.cursor_y = 2;
            p.row_h = h;
            out_x = 2;
            out_y = 2;
            p.last_used_seq = ++use_counter_;
            p.last_used_frame = cur_frame;
            return static_cast<int>(i);
        }
    }

    // 3. Evict LRU page: prefer a page NOT touched during the current frame first.
    // Even if all pages were touched this frame, Deko3dBackend::destroy_texture defers
    // handle erasure & GPU resource release until after execute_draw_list() at end_frame()!
    std::size_t victim = kMaxPages;
    std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
    for (std::size_t i = 0u; i < kMaxPages; ++i) {
        if (pages_[i].last_used_frame < cur_frame && pages_[i].last_used_seq < oldest) {
            oldest = pages_[i].last_used_seq;
            victim = i;
        }
    }
    if (victim == kMaxPages) {
        oldest = std::numeric_limits<std::uint64_t>::max();
        victim = 0u;
        for (std::size_t i = 0u; i < kMaxPages; ++i) {
            if (pages_[i].last_used_seq < oldest) {
                oldest = pages_[i].last_used_seq;
                victim = i;
            }
        }
    }

    const TextureHandle old_tex = pages_[victim].tex;
    if (old_tex != 0u) {
        gpu.destroy_texture(old_tex);
    }
    std::erase_if(glyphs_, [victim](const auto& kv) {
        return kv.second.page_idx == static_cast<std::uint8_t>(victim);
    });

    AtlasPage& vp = pages_[victim];
    vp = AtlasPage{};
    vp.tex = gpu.create_texture(kPageDim, kPageDim, TextureFormat::R8, nullptr,
                                /*dynamic_lru=*/false);
    if (vp.tex == 0u) return -1;
    out_x = 2;
    out_y = 2;
    vp.cursor_x = 2 + pad_w;
    vp.cursor_y = 2;
    vp.row_h = h;
    vp.last_used_seq = ++use_counter_;
    vp.last_used_frame = cur_frame;
    return static_cast<int>(victim);
}

const FontAtlas::GlyphEntry* FontAtlas::resolve_glyph(Deko3dBackend& gpu, std::uint32_t codepoint,
                                                      int pixel_size) {
    if (faces_.empty() || pixel_size < 8) return nullptr;
    const std::uint64_t key = make_glyph_key(codepoint, pixel_size);
    if (auto it = glyphs_.find(key); it != glyphs_.end()) {
        pages_[it->second.page_idx].last_used_seq = ++use_counter_;
        pages_[it->second.page_idx].last_used_frame = gpu.frame_index();
        return &it->second;
    }

    const int raster_px = std::clamp(pixel_size, 10, 96);
    FT_Face chosen = nullptr;
    FT_UInt gidx = 0u;
    const bool is_nx_pua = (codepoint >= 0xE000u && codepoint <= 0xE1FFu);
    if (is_nx_pua && nintendo_ext_face_) {
        const FT_UInt idx = FT_Get_Char_Index(nintendo_ext_face_, codepoint);
        if (idx != 0u) {
            chosen = nintendo_ext_face_;
            gidx = idx;
        }
    }
    if (!chosen && is_nx_pua) {
        // SharedFontService::ui_font_chain() appends NintendoExt at the tail; search in reverse
        // for U+E000..U+E1FF so CJK/Standard PUA glyphs can never shadow Nintendo button icons.
        for (auto it = faces_.rbegin(); it != faces_.rend(); ++it) {
            const FT_UInt idx = FT_Get_Char_Index(*it, codepoint);
            if (idx != 0u) {
                chosen = *it;
                gidx = idx;
                break;
            }
        }
    }
    if (!chosen) {
        for (FT_Face f : faces_) {
            const FT_UInt idx = FT_Get_Char_Index(f, codepoint);
            if (idx != 0u) {
                chosen = f;
                gidx = idx;
                break;
            }
        }
    }
    if (!chosen) {
        chosen = faces_.front();
        gidx = FT_Get_Char_Index(chosen, codepoint);
    }

    if (FT_Set_Pixel_Sizes(chosen, 0u, static_cast<FT_UInt>(raster_px)) != 0) {
        return nullptr;
    }
    if (FT_Load_Glyph(chosen, gidx, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) != 0) {
        return nullptr;
    }

    const FT_GlyphSlot slot = chosen->glyph;
    const int bw = static_cast<int>(slot->bitmap.width);
    const int bh = static_cast<int>(slot->bitmap.rows);

    // Use real FreeType face ascender (`face->size->metrics.ascender >> 6`) rather than hardcoded 0.84f.
    const FT_Pos raw_asc = chosen->size ? chosen->size->metrics.ascender : 0;
    const float real_ascender = (raw_asc > 0)
        ? static_cast<float>(raw_asc >> 6)
        : std::round(static_cast<float>(raster_px) * 0.84f);

    GlyphEntry ge{};
    ge.width = static_cast<float>(bw);
    ge.height = static_cast<float>(bh);
    ge.bearing_x = static_cast<float>(slot->bitmap_left);
    ge.bearing_y = static_cast<float>(slot->bitmap_top);
    ge.advance = static_cast<float>(slot->advance.x) / 64.0f;
    ge.ascender = real_ascender;
    ge.pixel_mode = slot->bitmap.pixel_mode;

    if (bw > 0 && bh > 0 && slot->bitmap.buffer != nullptr) {
        std::vector<std::uint8_t> tight;
        if (!unpack_bitmap_to_r8(slot->bitmap.width, slot->bitmap.rows, slot->bitmap.pitch,
                                 slot->bitmap.pixel_mode, slot->bitmap.num_grays,
                                 slot->bitmap.buffer, tight)) {
            return nullptr;
        }

        int ax = 0;
        int ay = 0;
        const int page_i = allocate_rect(gpu, bw, bh, ax, ay);
        if (page_i < 0) return nullptr;

        gpu.update_texture_subrect(pages_[static_cast<std::size_t>(page_i)].tex,
                                   ax, ay, bw, bh, tight.data());

        constexpr float kInvDim = 1.0f / static_cast<float>(kPageDim);
        ge.page_idx = static_cast<std::uint8_t>(page_i);
        ge.uv = RectF{
            static_cast<float>(ax) * kInvDim,
            static_cast<float>(ay) * kInvDim,
            static_cast<float>(bw) * kInvDim,
            static_cast<float>(bh) * kInvDim,
        };
    }

    auto [ins, ok] = glyphs_.emplace(key, ge);
    (void)ok;
    return &ins->second;
}

bool FontAtlas::probe_glyph(Deko3dBackend& gpu, std::uint32_t codepoint, int pixel_size,
                            GlyphMetrics& out_metrics) {
    const GlyphEntry* g = resolve_glyph(gpu, codepoint, pixel_size);
    if (!g) return false;
    out_metrics.width = g->width;
    out_metrics.height = g->height;
    out_metrics.bearing_x = g->bearing_x;
    out_metrics.bearing_y = g->bearing_y;
    out_metrics.advance = g->advance;
    out_metrics.ascender = g->ascender;
    out_metrics.pixel_mode = g->pixel_mode;
    return true;
}

float FontAtlas::measure_width(Deko3dBackend& gpu, std::string_view utf8_text, int pixel_size) {
    float pen_x = 0.0f;
    std::size_t idx = 0u;
    while (idx < utf8_text.size()) {
        const std::uint32_t cp = next_utf8_codepoint(utf8_text, idx);
        if (cp == 0u || cp == '\n' || cp == '\r') continue;
        if (const GlyphEntry* g = resolve_glyph(gpu, cp, pixel_size)) {
            pen_x += g->advance;
        }
    }
    return pen_x;
}

float FontAtlas::draw_codepoint(Deko3dBackend& gpu, std::uint32_t cp, float x, float y,
                                int pixel_size, Color4 color, bool drop_shadow, bool outline) {
    const GlyphEntry* g = resolve_glyph(gpu, cp, pixel_size);
    if (!g) return 0.0f;
    if (g->width > 0.0f && g->height > 0.0f) {
        const TextureHandle ptex = pages_[g->page_idx].tex;
        if (ptex != 0u) {
            const float baseline_y = std::round(y + g->ascender);
            const RectF dst{
                std::round(x + g->bearing_x),
                std::round(baseline_y - g->bearing_y),
                g->width,
                g->height,
            };
            if (outline) {
                const Color4 stroke = Color4::rgba(
                    8u, 10u, 14u, static_cast<std::uint8_t>(static_cast<float>(color.a) * 0.88f));
                static constexpr float kOffsets[8][2] = {
                    {-1.2f, 0.0f}, {1.2f, 0.0f}, {0.0f, -1.2f}, {0.0f, 1.2f},
                    {-0.9f, -0.9f}, {0.9f, -0.9f}, {-0.9f, 0.9f}, {0.9f, 0.9f},
                };
                for (const auto& off : kOffsets) {
                    gpu.draw_quad(RectF{dst.x + off[0], dst.y + off[1], dst.w, dst.h},
                                  g->uv, ptex, stroke, /*is_r8_glyph=*/true);
                }
            } else if (drop_shadow) {
                gpu.draw_quad(RectF{dst.x + 1.5f, dst.y + 1.8f, dst.w, dst.h},
                              g->uv, ptex,
                              Color4::rgba(0u, 0u, 0u,
                                           static_cast<std::uint8_t>(static_cast<float>(color.a) * 0.78f)),
                              /*is_r8_glyph=*/true);
            }
            gpu.draw_quad(dst, g->uv, ptex, color, /*is_r8_glyph=*/true);
        }
    }
    return g->advance;
}

float FontAtlas::draw_text(Deko3dBackend& gpu, std::string_view utf8_text, float x, float y,
                           int pixel_size, Color4 color, float max_width,
                           bool drop_shadow, bool outline) {
    if (utf8_text.empty() || color.a == 0u) return 0.0f;

    float ellipsis_w = 0.0f;
    const bool clamp_w = (max_width > 4.0f);
    if (clamp_w) {
        const float full_w = measure_width(gpu, utf8_text, pixel_size);
        if (full_w > max_width) {
            if (const GlyphEntry* eg = resolve_glyph(gpu, 0x2026u, pixel_size)) {
                ellipsis_w = eg->advance;
            }
        } else {
            ellipsis_w = -1.0f;
        }
    }

    float pen_x = std::round(x);
    std::size_t idx = 0u;
    while (idx < utf8_text.size()) {
        const std::uint32_t cp = next_utf8_codepoint(utf8_text, idx);
        if (cp == 0u || cp == '\n' || cp == '\r') continue;
        const GlyphEntry* g = resolve_glyph(gpu, cp, pixel_size);
        if (!g) continue;

        if (clamp_w && ellipsis_w > 0.0f && (pen_x - x + g->advance + ellipsis_w) > max_width) {
            pen_x += draw_codepoint(gpu, 0x2026u, pen_x, y, pixel_size, color, drop_shadow, outline);
            break;
        }
        pen_x += draw_codepoint(gpu, cp, pen_x, y, pixel_size, color, drop_shadow, outline);
    }

    return pen_x - x;
}

} // namespace winter::rhi
