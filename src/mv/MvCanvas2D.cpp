#include "mv/MvCanvas2D.hpp"

#include "rhi/FontAtlas.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <utility>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H

namespace winter::mv {

namespace {

inline constexpr float kPi = 3.14159265358979323846f;
inline constexpr float kTwoPi = 6.28318530717958647692f;
inline constexpr std::size_t kMaxFontFileBytes = 64u * 1024u * 1024u;
inline constexpr std::size_t kMaxGlyphCacheEntries = 4096u;
inline constexpr std::size_t kMaxStrokeCacheEntries = 4096u;

inline void blend_src_over_u8(std::uint8_t* d, std::uint8_t sr, std::uint8_t sg,
                              std::uint8_t sb, std::uint8_t sa) noexcept {
    if (sa == 0u) return;
    const std::uint8_t da = d[3];
    if (sa == 255u || da == 0u) {
        d[0] = sr;
        d[1] = sg;
        d[2] = sb;
        d[3] = sa;
        return;
    }
    if (da == 255u) {
        const unsigned a = sa;
        const unsigned inv = 255u - a;
        d[0] = static_cast<std::uint8_t>((sr * a + d[0] * inv + 127u) / 255u);
        d[1] = static_cast<std::uint8_t>((sg * a + d[1] * inv + 127u) / 255u);
        d[2] = static_cast<std::uint8_t>((sb * a + d[2] * inv + 127u) / 255u);
        return;
    }
    const std::uint32_t inv = 255u - sa;
    const std::uint32_t sa_255 = static_cast<std::uint32_t>(sa) * 255u;
    const std::uint32_t da_inv = static_cast<std::uint32_t>(da) * inv;
    const std::uint32_t out_a_255 = sa_255 + da_inv;
    if (out_a_255 == 0u) {
        d[0] = d[1] = d[2] = d[3] = 0u;
        return;
    }
    const std::uint32_t half = out_a_255 >> 1;
    d[0] = static_cast<std::uint8_t>((sr * sa_255 + d[0] * da_inv + half) / out_a_255);
    d[1] = static_cast<std::uint8_t>((sg * sa_255 + d[1] * da_inv + half) / out_a_255);
    d[2] = static_cast<std::uint8_t>((sb * sa_255 + d[2] * da_inv + half) / out_a_255);
    d[3] = static_cast<std::uint8_t>((out_a_255 + 127u) / 255u);
}

struct StrokeTapU8 {
    std::int8_t dx = 0;
    std::int8_t dy = 0;
    std::uint8_t w = 0u;
};

struct StrokeCacheKey {
    std::uintptr_t face_id = 0u;
    std::uint32_t codepoint = 0u;
    int pixel_size = 0;
    std::uint8_t flags = 0u;
    std::uint16_t radius_q16 = 0u; // clamp(lround(radius * 16), 8, 256)

    bool operator==(const StrokeCacheKey&) const noexcept = default;
};

struct StrokeCacheKeyHash {
    std::size_t operator()(const StrokeCacheKey& k) const noexcept {
        std::size_t h = std::hash<std::uintptr_t>{}(k.face_id);
        h ^= std::hash<std::uint32_t>{}(k.codepoint) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        const std::uint64_t packed =
            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.pixel_size)) << 24) |
            (static_cast<std::uint64_t>(k.radius_q16) << 8) | k.flags;
        h ^= std::hash<std::uint64_t>{}(packed) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

inline std::uint8_t clamp_u8_f(float v) noexcept {
    if (!(v > 0.0f)) return 0u;
    if (v >= 255.0f) return 255u;
    return static_cast<std::uint8_t>(v + 0.5f);
}

inline std::uint8_t clamp_u8_i(int v) noexcept {
    if (v <= 0) return 0u;
    if (v >= 255) return 255u;
    return static_cast<std::uint8_t>(v);
}

std::uint16_t quantize_stroke_radius(float radius) noexcept {
    const float r = std::clamp(radius, 0.5f, 16.0f);
    return static_cast<std::uint16_t>(std::clamp<int>(static_cast<int>(std::lround(r * 16.0f)), 8, 256));
}

std::vector<StrokeTapU8> build_stroke_taps(std::uint16_t radius_q16) {
    const float radius = static_cast<float>(radius_q16) / 16.0f;
    const int ir = static_cast<int>(std::ceil(radius));
    std::vector<StrokeTapU8> taps;
    taps.reserve(static_cast<std::size_t>((2 * ir + 1) * (2 * ir + 1)));
    for (int dy = -ir; dy <= ir; ++dy) {
        for (int dx = -ir; dx <= ir; ++dx) {
            const float dist = std::sqrt(static_cast<float>(dx * dx + dy * dy));
            const float wf = std::clamp(radius + 0.5f - dist, 0.0f, 1.0f);
            const std::uint8_t wu = clamp_u8_f(wf * 255.0f);
            if (wu > 0u) {
                taps.push_back(StrokeTapU8{static_cast<std::int8_t>(dx),
                                           static_cast<std::int8_t>(dy), wu});
            }
        }
    }
    return taps;
}

std::string_view trim_ascii(std::string_view s) noexcept {
    auto is_ws = [](char c) noexcept {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (!s.empty() && is_ws(s.front())) s.remove_prefix(1u);
    while (!s.empty() && is_ws(s.back())) s.remove_suffix(1u);
    return s;
}

std::string normalize_family_token(std::string_view s) {
    s = trim_ascii(s);
    if (s.size() >= 2u && ((s.front() == '"' && s.back() == '"') ||
                           (s.front() == '\'' && s.back() == '\''))) {
        s.remove_prefix(1u);
        s.remove_suffix(1u);
        s = trim_ascii(s);
    }
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0u; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::uint32_t next_utf8_cp(std::string_view s, std::size_t& idx) noexcept {
    if (idx >= s.size()) return 0u;
    const auto b0 = static_cast<unsigned char>(s[idx++]);
    if (b0 < 0x80u) return b0;
    if ((b0 & 0xE0u) == 0xC0u && idx < s.size()) {
        const auto b1 = static_cast<unsigned char>(s[idx]);
        if ((b1 & 0xC0u) == 0x80u) {
            ++idx;
            const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x1Fu) << 6) |
                                     static_cast<std::uint32_t>(b1 & 0x3Fu);
            return (cp >= 0x80u) ? cp : 0xFFFDu;
        }
    } else if ((b0 & 0xF0u) == 0xE0u && idx + 1u < s.size()) {
        const auto b1 = static_cast<unsigned char>(s[idx]);
        const auto b2 = static_cast<unsigned char>(s[idx + 1u]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            idx += 2u;
            const std::uint32_t cp = (static_cast<std::uint32_t>(b0 & 0x0Fu) << 12) |
                                     (static_cast<std::uint32_t>(b1 & 0x3Fu) << 6) |
                                     static_cast<std::uint32_t>(b2 & 0x3Fu);
            return (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) ? cp : 0xFFFDu;
        }
    } else if ((b0 & 0xF8u) == 0xF0u && idx + 2u < s.size()) {
        const auto b1 = static_cast<unsigned char>(s[idx]);
        const auto b2 = static_cast<unsigned char>(s[idx + 1u]);
        const auto b3 = static_cast<unsigned char>(s[idx + 2u]);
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

int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool parse_float_token(std::string_view tok, float& out, bool& is_percent) noexcept {
    tok = trim_ascii(tok);
    is_percent = false;
    if (tok.empty()) return false;
    if (tok.back() == '%') {
        is_percent = true;
        tok.remove_suffix(1u);
        tok = trim_ascii(tok);
        if (tok.empty()) return false;
    }
    char buf[64]{};
    if (tok.size() >= sizeof(buf)) return false;
    std::memcpy(buf, tok.data(), tok.size());
    buf[tok.size()] = '\0';
    char* endp = nullptr;
    const float v = std::strtof(buf, &endp);
    if (endp != buf + tok.size() || !std::isfinite(v)) return false;
    out = v;
    return true;
}

// W3C Compositing and Blending Level 1 non-separable helpers (for Canvas2D 'saturation').
struct RgbF {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
};

inline float w3c_lum(RgbF c) noexcept { return 0.3f * c.r + 0.59f * c.g + 0.11f * c.b; }

inline float w3c_sat(RgbF c) noexcept {
    return std::max({c.r, c.g, c.b}) - std::min({c.r, c.g, c.b});
}

inline RgbF w3c_clip_color(RgbF c) noexcept {
    const float l = w3c_lum(c);
    const float n = std::min({c.r, c.g, c.b});
    const float x = std::max({c.r, c.g, c.b});
    if (n < 0.0f && (l - n) > 1e-6f) {
        const float k = l / (l - n);
        c.r = l + (c.r - l) * k;
        c.g = l + (c.g - l) * k;
        c.b = l + (c.b - l) * k;
    }
    if (x > 1.0f && (x - l) > 1e-6f) {
        const float k = (1.0f - l) / (x - l);
        c.r = l + (c.r - l) * k;
        c.g = l + (c.g - l) * k;
        c.b = l + (c.b - l) * k;
    }
    return {std::clamp(c.r, 0.0f, 1.0f), std::clamp(c.g, 0.0f, 1.0f), std::clamp(c.b, 0.0f, 1.0f)};
}

inline RgbF w3c_set_lum(RgbF c, float l) noexcept {
    const float d = l - w3c_lum(c);
    return w3c_clip_color({c.r + d, c.g + d, c.b + d});
}

inline RgbF w3c_set_sat(RgbF c, float s) noexcept {
    float vals[3] = {c.r, c.g, c.b};
    int idx[3] = {0, 1, 2};
    if (vals[idx[0]] > vals[idx[1]]) std::swap(idx[0], idx[1]);
    if (vals[idx[1]] > vals[idx[2]]) std::swap(idx[1], idx[2]);
    if (vals[idx[0]] > vals[idx[1]]) std::swap(idx[0], idx[1]);
    float& cmin = vals[idx[0]];
    float& cmid = vals[idx[1]];
    float& cmax = vals[idx[2]];
    if (cmax > cmin) {
        cmid = ((cmid - cmin) * s) / (cmax - cmin);
        cmax = s;
    } else {
        cmid = 0.0f;
        cmax = 0.0f;
    }
    cmin = 0.0f;
    return {vals[0], vals[1], vals[2]};
}

struct GlyphCacheKey {
    std::uintptr_t face_id = 0u;
    std::uint32_t codepoint = 0u;
    int pixel_size = 0;
    std::uint8_t flags = 0u; // bit0=bold, bit1=italic

    bool operator==(const GlyphCacheKey&) const noexcept = default;
};

struct GlyphCacheKeyHash {
    std::size_t operator()(const GlyphCacheKey& k) const noexcept {
        std::size_t h = std::hash<std::uintptr_t>{}(k.face_id);
        h ^= std::hash<std::uint32_t>{}(k.codepoint) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<std::uint64_t>{}(
                 (static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.pixel_size)) << 8) |
                 k.flags) +
             0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct FaceGidKey {
    std::uintptr_t face_id = 0u;
    FT_UInt gid = 0u;

    bool operator==(const FaceGidKey&) const noexcept = default;
};

struct FaceGidKeyHash {
    std::size_t operator()(const FaceGidKey& k) const noexcept {
        std::size_t h = std::hash<std::uintptr_t>{}(k.face_id);
        h ^= std::hash<std::uint32_t>{}(static_cast<std::uint32_t>(k.gid)) +
             0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

inline constexpr std::size_t kMaxGlyphProbeCacheEntries = 16384u;

bool is_blank_allowed_codepoint(std::uint32_t cp) noexcept {
    if (cp <= 0x0020u) return true;
    if (cp >= 0x007Fu && cp <= 0x00A0u) return true;
    if (cp == 0x00ADu || cp == 0x1680u || cp == 0x180Eu) return true;
    if (cp >= 0x2000u && cp <= 0x200Fu) return true;
    if (cp == 0x2028u || cp == 0x2029u || (cp >= 0x202Au && cp <= 0x202Fu)) return true;
    if (cp == 0x205Fu || (cp >= 0x2060u && cp <= 0x206Fu)) return true;
    if (cp == 0x3000u || cp == 0xFEFFu || (cp >= 0xFE00u && cp <= 0xFE0Fu)) return true;
    return false;
}

} // namespace

// ============================================================================
// MvFontRegistry
// ============================================================================

struct MvFontRegistry::Impl {
    struct OwnedFont {
        std::vector<std::uint8_t> bytes;
        FT_Face face = nullptr;
    };

    FT_Library ft_lib = nullptr;
    std::vector<FT_Face> cjk_fallback_faces;
    FT_Face nintendo_ext_face = nullptr;
    std::vector<std::unique_ptr<OwnedFont>> owned_fonts;
    FlatMap<std::string, std::size_t, std::less<>> named_fonts; // normalized family -> index in owned_fonts
    FlatMap<std::string, std::uint8_t, std::less<>> missing_fallbacks; // normalized family -> prefer_system_cjk (0/1)
    mutable std::unordered_map<GlyphCacheKey, RasterGlyph, GlyphCacheKeyHash> glyph_cache;
    mutable std::unordered_map<StrokeCacheKey, RasterGlyph, StrokeCacheKeyHash> stroke_cache;
    mutable std::unordered_map<std::uint16_t, std::vector<StrokeTapU8>> tap_kernel_cache;
    mutable std::unordered_map<FaceGidKey, std::uint8_t, FaceGidKeyHash> glyph_nonempty_cache;
    mutable std::uint32_t batch_depth = 0u;

    void clear_caches() noexcept {
        glyph_cache.clear();
        stroke_cache.clear();
        glyph_nonempty_cache.clear();
    }

    const std::vector<StrokeTapU8>& get_stroke_taps(std::uint16_t radius_q16) const {
        auto it = tap_kernel_cache.find(radius_q16);
        if (it != tap_kernel_cache.end()) return it->second;
        if (tap_kernel_cache.size() >= 64u) tap_kernel_cache.clear();
        auto [ins_it, _] = tap_kernel_cache.emplace(radius_q16, build_stroke_taps(radius_q16));
        return ins_it->second;
    }

    void clear_all() {
        clear_caches();
        missing_fallbacks.clear();
        named_fonts.clear();
        for (auto& of : owned_fonts) {
            if (of && of->face) {
                FT_Done_Face(of->face);
                of->face = nullptr;
            }
        }
        owned_fonts.clear();
        if (nintendo_ext_face) {
            FT_Done_Face(nintendo_ext_face);
            nintendo_ext_face = nullptr;
        }
        for (FT_Face f : cjk_fallback_faces) {
            if (f) FT_Done_Face(f);
        }
        cjk_fallback_faces.clear();
        if (ft_lib) {
            FT_Done_FreeType(ft_lib);
            ft_lib = nullptr;
        }
    }

    std::size_t ref_count_slot(std::size_t idx) const noexcept {
        std::size_t n = 0u;
        for (const auto& kv : named_fonts) {
            if (kv.second == idx) ++n;
        }
        return n;
    }

    std::size_t alloc_slot(std::unique_ptr<OwnedFont> entry) {
        for (std::size_t i = 0u; i < owned_fonts.size(); ++i) {
            if (!owned_fonts[i]) {
                owned_fonts[i] = std::move(entry);
                return i;
            }
        }
        const std::size_t idx = owned_fonts.size();
        owned_fonts.push_back(std::move(entry));
        return idx;
    }

    void release_slot_if_unused(std::size_t idx) noexcept {
        if (idx >= owned_fonts.size() || !owned_fonts[idx]) return;
        if (ref_count_slot(idx) > 0u) return;
        if (owned_fonts[idx]->face) {
            FT_Done_Face(owned_fonts[idx]->face);
            owned_fonts[idx]->face = nullptr;
        }
        owned_fonts[idx].reset();
    }

    FT_Face find_named_face(std::string_view norm_family) const noexcept {
        auto it = named_fonts.find(norm_family);
        if (it == named_fonts.end() || it->second >= owned_fonts.size()) return nullptr;
        return owned_fonts[it->second] ? owned_fonts[it->second]->face : nullptr;
    }

    bool glyph_has_ink(FT_Face f, FT_UInt gid) const {
        const FaceGidKey key{reinterpret_cast<std::uintptr_t>(f), gid};
        auto it = glyph_nonempty_cache.find(key);
        if (it != glyph_nonempty_cache.end()) {
            return it->second != 0u;
        }

        bool non_empty = false;
        if (FT_IS_SCALABLE(f)) {
            if (FT_Load_Glyph(f, gid, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP) == 0 && f->glyph) {
                if (f->glyph->format == FT_GLYPH_FORMAT_OUTLINE) {
                    non_empty = (f->glyph->outline.n_contours > 0 && f->glyph->outline.n_points > 0);
                } else if (f->glyph->format == FT_GLYPH_FORMAT_BITMAP) {
                    non_empty = (f->glyph->bitmap.width > 0u && f->glyph->bitmap.rows > 0u);
                }
            }
            if (!non_empty && f->num_fixed_sizes > 0 && f->available_sizes) {
                if (FT_Select_Size(f, 0) == 0 &&
                    FT_Load_Glyph(f, gid, FT_LOAD_DEFAULT) == 0 && f->glyph &&
                    f->glyph->format == FT_GLYPH_FORMAT_BITMAP) {
                    non_empty = (f->glyph->bitmap.width > 0u && f->glyph->bitmap.rows > 0u);
                }
            }
        } else if (f->num_fixed_sizes > 0 && f->available_sizes) {
            if (FT_Select_Size(f, 0) == 0 &&
                FT_Load_Glyph(f, gid, FT_LOAD_DEFAULT) == 0 && f->glyph) {
                if (f->glyph->format == FT_GLYPH_FORMAT_BITMAP) {
                    non_empty = (f->glyph->bitmap.width > 0u && f->glyph->bitmap.rows > 0u);
                } else if (f->glyph->format == FT_GLYPH_FORMAT_OUTLINE) {
                    non_empty = (f->glyph->outline.n_contours > 0 && f->glyph->outline.n_points > 0);
                }
            }
        }

        if (glyph_nonempty_cache.size() >= kMaxGlyphProbeCacheEntries) {
            glyph_nonempty_cache.clear();
        }
        glyph_nonempty_cache.emplace(key, non_empty ? std::uint8_t{1u} : std::uint8_t{0u});
        return non_empty;
    }

    bool face_has_usable_glyph(FT_Face f, std::uint32_t cp, FT_UInt& out_gid) const {
        if (!f) return false;
        const FT_UInt gid = FT_Get_Char_Index(f, cp);
        if (gid == 0u) return false;
        if (!is_blank_allowed_codepoint(cp) && !glyph_has_ink(f, gid)) {
            return false;
        }
        out_gid = gid;
        return true;
    }

    FT_Face resolve_face(std::string_view family_list, std::uint32_t cp,
                         FT_UInt& out_gid) const {
        out_gid = 0u;
        // 1. Independent priority routing for Switch NintendoExt button icons (U+E000..U+E1FF).
        if (cp >= 0xE000u && cp <= 0xE1FFu && nintendo_ext_face) {
            if (face_has_usable_glyph(nintendo_ext_face, cp, out_gid)) {
                return nintendo_ext_face;
            }
        }

        auto try_face = [&](FT_Face f) -> FT_Face {
            return face_has_usable_glyph(f, cp, out_gid) ? f : nullptr;
        };

        auto try_cjk_fallbacks = [&]() -> FT_Face {
            for (FT_Face f : cjk_fallback_faces) {
                if (FT_Face hit = try_face(f)) return hit;
            }
            return nullptr;
        };

        FT_Face game_font = find_named_face("gamefont");

        // 2. Requested CSS font-family list (comma-separated).
        std::size_t pos = 0u;
        while (pos < family_list.size()) {
            std::size_t comma = family_list.find(',', pos);
            if (comma == std::string_view::npos) comma = family_list.size();
            const std::string tok = normalize_family_token(family_list.substr(pos, comma - pos));
            pos = (comma < family_list.size()) ? (comma + 1u) : family_list.size();
            if (tok.empty()) continue;

            if (FT_Face named = find_named_face(tok)) {
                if (FT_Face hit = try_face(named)) return hit;
            } else {
                auto mit = missing_fallbacks.find(tok);
                if (mit != missing_fallbacks.end()) {
                    if (mit->second != 0u) {
                        // Missing font preferring system CJK (e.g. missing fallback on Switch ->
                        // ChineseSimplified; on host without system fonts -> GameFont / LOLITA.ttf).
                        if (FT_Face hit = try_cjk_fallbacks()) return hit;
                        if (FT_Face hit = try_face(game_font)) return hit;
                    } else {
                        if (FT_Face hit = try_face(game_font)) return hit;
                        if (FT_Face hit = try_cjk_fallbacks()) return hit;
                    }
                }
            }
        }

        // 3. Global fallback chain: GameFont -> cjk_fallback -> any owned face.
        if (FT_Face hit = try_face(game_font)) return hit;
        if (FT_Face hit = try_cjk_fallbacks()) return hit;
        for (const auto& of : owned_fonts) {
            if (of) {
                if (FT_Face hit = try_face(of->face)) return hit;
            }
        }

        // 4. Last resort: return first available face with glyph 0 (.notdef) so layout advances.
        if (game_font) return game_font;
        if (!cjk_fallback_faces.empty()) return cjk_fallback_faces[0];
        for (const auto& of : owned_fonts) {
            if (of && of->face) return of->face;
        }
        if (nintendo_ext_face) return nintendo_ext_face;
        return nullptr;
    }

    static float sdf_segment(float px, float py, float ax, float ay, float bx, float by) noexcept {
        const float pax = px - ax;
        const float pay = py - ay;
        const float bax = bx - ax;
        const float bay = by - ay;
        const float denom = bax * bax + bay * bay;
        const float h = (denom > 1e-8f) ? std::clamp((pax * bax + pay * bay) / denom, 0.0f, 1.0f)
                                        : 0.0f;
        const float dx = pax - bax * h;
        const float dy = pay - bay * h;
        return std::sqrt(dx * dx + dy * dy);
    }

    static float sdf_rounded_box_4r(float px, float py, float bx, float by,
                                    float r_tl, float r_tr, float r_br, float r_bl) noexcept {
        const float r = (py < 0.0f) ? ((px < 0.0f) ? r_tl : r_tr) : ((px < 0.0f) ? r_bl : r_br);
        const float qx = std::fabs(px) - bx + r;
        const float qy = std::fabs(py) - by + r;
        const float mx = std::max(qx, 0.0f);
        const float my = std::max(qy, 0.0f);
        return std::min(std::max(qx, qy), 0.0f) + std::sqrt(mx * mx + my * my) - r;
    }

    // Distance to bold uppercase stroke glyphs in normalized box coordinates [-1..1] x [-1..1]
    // (negative inside the cutout stroke).
    static float sdf_letter(char ch, float x, float y, float sw) noexcept {
        float d = 10.0f;
        auto seg = [&](float x0, float y0, float x1, float y1) noexcept {
            d = std::min(d, sdf_segment(x, y, x0, y0, x1, y1));
        };
        switch (ch) {
        case 'A':
            seg(-0.46f, 0.50f, 0.00f, -0.54f);
            seg(0.00f, -0.54f, 0.46f, 0.50f);
            seg(-0.28f, 0.14f, 0.28f, 0.14f);
            break;
        case 'B': {
            seg(-0.36f, -0.52f, -0.36f, 0.52f);
            seg(-0.36f, -0.52f, 0.08f, -0.52f);
            seg(-0.36f, -0.02f, 0.10f, -0.02f);
            seg(-0.36f, 0.52f, 0.12f, 0.52f);
            // Upper & lower right bowls
            const float cx1 = 0.08f, cy1 = -0.27f, r1 = 0.25f;
            if (x >= cx1) d = std::min(d, std::fabs(std::hypot(x - cx1, y - cy1) - r1));
            const float cx2 = 0.12f, cy2 = 0.25f, r2 = 0.27f;
            if (x >= cx2) d = std::min(d, std::fabs(std::hypot(x - cx2, y - cy2) - r2));
            break;
        }
        case 'X':
            seg(-0.42f, -0.50f, 0.42f, 0.50f);
            seg(0.42f, -0.50f, -0.42f, 0.50f);
            break;
        case 'Y':
            seg(-0.44f, -0.50f, 0.00f, 0.02f);
            seg(0.44f, -0.50f, 0.00f, 0.02f);
            seg(0.00f, 0.02f, 0.00f, 0.52f);
            break;
        case 'L':
            seg(-0.30f, -0.50f, -0.30f, 0.48f);
            seg(-0.30f, 0.48f, 0.36f, 0.48f);
            break;
        case 'R': {
            seg(-0.36f, -0.52f, -0.36f, 0.52f);
            seg(-0.36f, -0.52f, 0.08f, -0.52f);
            seg(-0.36f, 0.00f, 0.08f, 0.00f);
            const float cx = 0.08f, cy = -0.26f, r = 0.26f;
            if (x >= cx) d = std::min(d, std::fabs(std::hypot(x - cx, y - cy) - r));
            seg(0.04f, 0.02f, 0.38f, 0.52f);
            break;
        }
        case 'Z':
            seg(-0.38f, -0.48f, 0.38f, -0.48f);
            seg(0.38f, -0.48f, -0.38f, 0.48f);
            seg(-0.38f, 0.48f, 0.38f, 0.48f);
            break;
        case '+':
            seg(-0.48f, 0.00f, 0.48f, 0.00f);
            seg(0.00f, -0.48f, 0.00f, 0.48f);
            break;
        case '-':
            seg(-0.48f, 0.00f, 0.48f, 0.00f);
            break;
        default:
            break;
        }
        return d - sw;
    }

    // 4x4 supersampled procedural NintendoExt vector icon rasterizer for host headless builds
    // when Switch firmware `PlSharedFontType_NintendoExt` is absent.
    static void rasterize_nintendo_ext_fallback(std::uint32_t cp, int px, RasterGlyph& out) {
        const bool is_shoulder_single = (cp == 0xE0E4u || cp == 0xE0E5u);
        const bool is_shoulder_double = (cp == 0xE0E6u || cp == 0xE0E7u);
        const bool is_wide = is_shoulder_single || is_shoulder_double;
        const int h = std::max(8, static_cast<int>(std::lround(static_cast<float>(px) *
                                                               (is_wide ? 0.86f : 0.92f))));
        const int w = is_shoulder_double
                          ? std::max(h + 3, static_cast<int>(std::lround(static_cast<float>(px) * 1.24f)))
                          : (is_shoulder_single
                                 ? std::max(h + 2, static_cast<int>(std::lround(static_cast<float>(px) * 1.14f)))
                                 : h);

        out.width = w;
        out.height = h;
        out.bearing_x = std::max(1, static_cast<int>(std::lround(static_cast<float>(px) * 0.06f)));
        out.ascender = static_cast<float>(px) * 0.82f;
        out.bearing_y = static_cast<int>(std::lround(out.ascender * (is_wide ? 0.92f : 0.96f)));
        out.advance = static_cast<float>(w) + static_cast<float>(out.bearing_x) * 2.0f;
        out.alpha.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0u);

        const float aspect = static_cast<float>(w) / static_cast<float>(h);
        const float inv_w = 1.0f / static_cast<float>(w);
        const float inv_h = 1.0f / static_cast<float>(h);

        auto eval_solid = [&](float nx, float ny) noexcept -> bool {
            // nx in [-aspect, aspect], ny in [-1, 1]
            switch (cp) {
            case 0xE0E0u: // A
            case 0xE0E1u: // B
            case 0xE0E2u: // X
            case 0xE0E3u: // Y
            case 0xE0EFu: // +
            case 0xE0F0u: // -
            {
                const float outer = std::hypot(nx, ny) - 0.92f;
                if (outer > 0.0f) return false;
                char ch = 'A';
                if (cp == 0xE0E1u) ch = 'B';
                else if (cp == 0xE0E2u) ch = 'X';
                else if (cp == 0xE0E3u) ch = 'Y';
                else if (cp == 0xE0EFu) ch = '+';
                else if (cp == 0xE0F0u) ch = '-';
                const float sw = (cp == 0xE0EFu || cp == 0xE0F0u) ? 0.16f : 0.135f;
                return sdf_letter(ch, nx * 1.05f, ny * 1.05f, sw) > 0.0f;
            }
            case 0xE0E4u: // L
            case 0xE0E5u: // R
            {
                const float bx = aspect * 0.92f;
                const float by = 0.84f;
                const float r_big = 0.62f;
                const float r_sm = 0.22f;
                const float outer = (cp == 0xE0E4u)
                                        ? sdf_rounded_box_4r(nx, ny, bx, by, r_big, r_sm, r_sm, r_sm)
                                        : sdf_rounded_box_4r(nx, ny, bx, by, r_sm, r_big, r_sm, r_sm);
                if (outer > 0.0f) return false;
                const char ch = (cp == 0xE0E4u) ? 'L' : 'R';
                const float lx = (cp == 0xE0E4u) ? (nx - 0.05f) : (nx + 0.05f);
                return sdf_letter(ch, lx * 1.18f, ny * 1.18f, 0.145f) > 0.0f;
            }
            case 0xE0E6u: // ZL
            case 0xE0E7u: // ZR
            {
                const float bx = aspect * 0.93f;
                const float by = 0.86f;
                const float r_big = 0.64f;
                const float r_mid = 0.34f;
                const float r_sm = 0.22f;
                const float outer = (cp == 0xE0E6u)
                                        ? sdf_rounded_box_4r(nx, ny, bx, by, r_big, r_mid, r_sm, r_sm)
                                        : sdf_rounded_box_4r(nx, ny, bx, by, r_mid, r_big, r_sm, r_sm);
                if (outer > 0.0f) return false;
                const float d_z = sdf_letter('Z', (nx + 0.44f) * 1.48f, ny * 1.32f, 0.135f);
                const char ch2 = (cp == 0xE0E6u) ? 'L' : 'R';
                const float d_2 = sdf_letter(ch2, (nx - 0.42f) * 1.48f, ny * 1.32f, 0.135f);
                return std::min(d_z, d_2) > 0.0f;
            }
            case 0xE0EAu: // D-Pad
            case 0xE0EBu: // D-Pad Up
            case 0xE0ECu: // D-Pad Down
            case 0xE0EDu: // D-Pad Left
            case 0xE0EEu: // D-Pad Right
            {
                const float arm_v = sdf_rounded_box_4r(nx, ny, 0.32f, 0.90f, 0.12f, 0.12f, 0.12f, 0.12f);
                const float arm_h = sdf_rounded_box_4r(nx, ny, 0.90f, 0.32f, 0.12f, 0.12f, 0.12f, 0.12f);
                const float cross = std::min(arm_v, arm_h);
                if (cross > 0.0f) return false;
                // Subtle center circular dimple cutout
                const float center = std::hypot(nx, ny) - 0.18f;
                if (center < 0.0f) return false;
                return true;
            }
            case 0xE100u: // Stick
            case 0xE101u: // L-Stick
            case 0xE102u: // R-Stick
            {
                const float dist = std::hypot(nx, ny);
                const bool outer_ring = (dist <= 0.94f && dist >= 0.78f);
                if (outer_ring) return true;
                if (dist > 0.66f) return false;
                if (cp == 0xE101u) return sdf_letter('L', nx * 1.48f, ny * 1.48f, 0.16f) > 0.0f;
                if (cp == 0xE102u) return sdf_letter('R', nx * 1.48f, ny * 1.48f, 0.16f) > 0.0f;
                return dist >= 0.22f;
            }
            default: {
                const float outer = std::hypot(nx, ny) - 0.88f;
                return outer <= 0.0f;
            }
            }
        };

        for (int y = 0; y < h; ++y) {
            std::uint8_t* row = out.alpha.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            for (int x = 0; x < w; ++x) {
                int hits = 0;
                for (int sy = 0; sy < 4; ++sy) {
                    const float ny = ((static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) * 0.25f) * inv_h) * 2.0f - 1.0f;
                    for (int sx = 0; sx < 4; ++sx) {
                        const float nx = (((static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) * 0.25f) * inv_w) * 2.0f - 1.0f) * aspect;
                        if (eval_solid(nx, ny)) ++hits;
                    }
                }
                row[x] = static_cast<std::uint8_t>((hits * 255 + 8) / 16);
            }
        }
    }

    const RasterGlyph* load_or_cache_glyph(std::string_view family, std::uint32_t cp,
                                           int pixel_size, bool bold, bool italic) const {
        if (!ft_lib) return nullptr;
        const int px = std::clamp(pixel_size, 6, 256);

        // Host fallback: 4x4 supersampled Switch-style vector NintendoExt glyphs when firmware
        // PlSharedFontType_NintendoExt is absent (Switch hardware uses `nintendo_ext_face` directly).
        if (!nintendo_ext_face && cp >= 0xE0E0u && cp <= 0xE105u) {
            const GlyphCacheKey key{static_cast<std::uintptr_t>(1u), cp, px, 0u};
            auto it = glyph_cache.find(key);
            if (it != glyph_cache.end()) {
                return &it->second;
            }
            RasterGlyph g{};
            rasterize_nintendo_ext_fallback(cp, px, g);
            if (batch_depth == 0u && glyph_cache.size() >= kMaxGlyphCacheEntries) {
                glyph_cache.clear();
            }
            auto [ins_it, _] = glyph_cache.emplace(key, std::move(g));
            return &ins_it->second;
        }

        FT_UInt gid = 0u;
        FT_Face face = resolve_face(family, cp, gid);
        if (!face) return nullptr;

        const std::uint8_t flags = static_cast<std::uint8_t>((bold ? 1u : 0u) | (italic ? 2u : 0u));
        const GlyphCacheKey key{reinterpret_cast<std::uintptr_t>(face), cp, px, flags};
        auto it = glyph_cache.find(key);
        if (it != glyph_cache.end()) {
            return &it->second;
        }

        if (FT_Set_Pixel_Sizes(face, 0u, static_cast<FT_UInt>(px)) != 0) {
            if (face->num_fixed_sizes > 0 && face->available_sizes) {
                int best = 0;
                int best_diff = std::abs(face->available_sizes[0].height - px);
                for (int i = 1; i < face->num_fixed_sizes; ++i) {
                    const int d = std::abs(face->available_sizes[i].height - px);
                    if (d < best_diff) {
                        best_diff = d;
                        best = i;
                    }
                }
                if (FT_Select_Size(face, best) != 0) return nullptr;
            } else {
                return nullptr;
            }
        }

        if (italic) {
            FT_Matrix slant{0x10000L, 0x03666L, 0L, 0x10000L}; // ~12 deg shear
            FT_Set_Transform(face, &slant, nullptr);
        } else {
            FT_Set_Transform(face, nullptr, nullptr);
        }

        const FT_Error load_err = FT_Load_Glyph(face, gid, FT_LOAD_DEFAULT);
        if (italic) {
            FT_Set_Transform(face, nullptr, nullptr);
        }
        if (load_err != 0) return nullptr;

        FT_GlyphSlot slot = face->glyph;
        bool emboldened = false;
        if (bold && slot->format == FT_GLYPH_FORMAT_OUTLINE) {
            const FT_Pos strength = std::max<FT_Pos>(48, static_cast<FT_Pos>(px) * 3);
            FT_Outline_Embolden(&slot->outline, strength);
            emboldened = true;
        }

        if (slot->format != FT_GLYPH_FORMAT_BITMAP) {
            if (FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL) != 0) return nullptr;
        }

        RasterGlyph g{};
        const FT_Bitmap& bmp = slot->bitmap;
        g.width = static_cast<int>(bmp.width);
        g.height = static_cast<int>(bmp.rows);
        g.bearing_x = slot->bitmap_left;
        g.bearing_y = slot->bitmap_top;
        g.advance = static_cast<float>(slot->advance.x) / 64.0f + (emboldened ? 1.0f : 0.0f);
        g.ascender = static_cast<float>(face->size->metrics.ascender) / 64.0f;
        if (!(g.ascender > 0.0f)) g.ascender = static_cast<float>(px) * 0.8f;

        if (bmp.width > 0u && bmp.rows > 0u && bmp.buffer) {
            if (!rhi::FontAtlas::unpack_bitmap_to_r8(bmp.width, bmp.rows, bmp.pitch,
                                                     bmp.pixel_mode, bmp.num_grays, bmp.buffer,
                                                     g.alpha)) {
                g.width = 0;
                g.height = 0;
                g.alpha.clear();
            }
        }

        if (batch_depth == 0u && glyph_cache.size() >= kMaxGlyphCacheEntries) {
            glyph_cache.clear();
        }
        auto [ins_it, _] = glyph_cache.emplace(key, std::move(g));
        return &ins_it->second;
    }

    const RasterGlyph* load_or_cache_stroked_glyph(std::string_view family, std::uint32_t cp,
                                                   int pixel_size, bool bold, bool italic,
                                                   float radius) const {
        if (!ft_lib) return nullptr;
        const int px = std::clamp(pixel_size, 6, 256);
        const std::uint16_t rq = quantize_stroke_radius(radius);

        std::uintptr_t face_id = 0u;
        std::uint8_t flags = 0u;
        if (!nintendo_ext_face && cp >= 0xE0E0u && cp <= 0xE105u) {
            face_id = static_cast<std::uintptr_t>(1u);
        } else {
            FT_UInt gid = 0u;
            FT_Face face = resolve_face(family, cp, gid);
            if (!face) return nullptr;
            face_id = reinterpret_cast<std::uintptr_t>(face);
            flags = static_cast<std::uint8_t>((bold ? 1u : 0u) | (italic ? 2u : 0u));
        }

        const StrokeCacheKey skey{face_id, cp, px, flags, rq};
        auto sit = stroke_cache.find(skey);
        if (sit != stroke_cache.end()) {
            return &sit->second;
        }

        const RasterGlyph* base = load_or_cache_glyph(family, cp, px, bold, italic);
        if (!base) return nullptr;

        RasterGlyph sg{};
        sg.advance = base->advance;
        sg.ascender = base->ascender;
        if (base->width <= 0 || base->height <= 0 || base->alpha.empty()) {
            sg.width = 0;
            sg.height = 0;
            sg.bearing_x = base->bearing_x;
            sg.bearing_y = base->bearing_y;
        } else {
            const float eff_radius = static_cast<float>(rq) / 16.0f;
            const int pad = static_cast<int>(std::ceil(eff_radius)) + 1;
            const int sw = base->width + pad * 2;
            const int sh = base->height + pad * 2;
            sg.width = sw;
            sg.height = sh;
            sg.bearing_x = base->bearing_x - pad;
            sg.bearing_y = base->bearing_y + pad;
            sg.alpha.assign(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh), 0u);

            const auto& taps = get_stroke_taps(rq);
            const int bw = base->width;
            const int bh = base->height;
            const std::uint8_t* src_a = base->alpha.data();
            std::uint8_t* dst_a = sg.alpha.data();
            for (int y0 = 0; y0 < bh; ++y0) {
                const std::uint8_t* srow =
                    src_a + static_cast<std::size_t>(y0) * static_cast<std::size_t>(bw);
                const int dy_base = y0 + pad;
                for (int x0 = 0; x0 < bw; ++x0) {
                    const unsigned v = srow[static_cast<std::size_t>(x0)];
                    if (v == 0u) continue;
                    const int dx_base = x0 + pad;
                    for (const StrokeTapU8& t : taps) {
                        const int nx = dx_base + t.dx;
                        const int ny = dy_base + t.dy;
                        const std::uint8_t c =
                            (t.w == 255u) ? static_cast<std::uint8_t>(v)
                                          : static_cast<std::uint8_t>((v * t.w + 127u) / 255u);
                        std::uint8_t& d =
                            dst_a[static_cast<std::size_t>(ny) * static_cast<std::size_t>(sw) +
                                  static_cast<std::size_t>(nx)];
                        if (c > d) d = c;
                    }
                }
            }
        }

        if (batch_depth == 0u && stroke_cache.size() >= kMaxStrokeCacheEntries) {
            stroke_cache.clear();
        }
        auto [ins_it, _] = stroke_cache.emplace(skey, std::move(sg));
        return &ins_it->second;
    }
};

MvFontRegistry::MvFontRegistry() : impl_(std::make_unique<Impl>()) {}

MvFontRegistry::~MvFontRegistry() { shutdown(); }

bool MvFontRegistry::init(std::span<const platform::FontFaceSpan> cjk_fallback,
                          platform::FontFaceSpan nintendo_ext) {
    shutdown();
    if (!impl_) impl_ = std::make_unique<Impl>();
    if (FT_Init_FreeType(&impl_->ft_lib) != 0) {
        impl_->ft_lib = nullptr;
        return false;
    }

    for (const auto& sp : cjk_fallback) {
        if (!sp.data || sp.size == 0u) continue;
        FT_Face face = nullptr;
        if (FT_New_Memory_Face(impl_->ft_lib, sp.data, static_cast<FT_Long>(sp.size), 0, &face) ==
                0 &&
            face) {
            (void)FT_Select_Charmap(face, FT_ENCODING_UNICODE);
            impl_->cjk_fallback_faces.push_back(face);
        }
    }

    if (nintendo_ext.data && nintendo_ext.size > 0u) {
        FT_Face ext_face = nullptr;
        if (FT_New_Memory_Face(impl_->ft_lib, nintendo_ext.data,
                               static_cast<FT_Long>(nintendo_ext.size), 0, &ext_face) == 0 &&
            ext_face) {
            (void)FT_Select_Charmap(ext_face, FT_ENCODING_UNICODE);
            impl_->nintendo_ext_face = ext_face;
        }
    }
    return true;
}

void MvFontRegistry::shutdown() {
    if (impl_) impl_->clear_all();
}

bool MvFontRegistry::is_initialized() const noexcept {
    return impl_ && impl_->ft_lib != nullptr;
}

bool MvFontRegistry::register_font_memory(std::string_view family_name,
                                          std::vector<std::uint8_t> ttf_bytes) {
    if (!is_initialized() || ttf_bytes.empty()) return false;
    const std::string key = normalize_family_token(family_name);
    if (key.empty()) return false;

    auto entry = std::make_unique<Impl::OwnedFont>();
    entry->bytes = std::move(ttf_bytes);
    if (FT_New_Memory_Face(impl_->ft_lib, entry->bytes.data(),
                           static_cast<FT_Long>(entry->bytes.size()), 0, &entry->face) != 0 ||
        !entry->face) {
        return false;
    }
    (void)FT_Select_Charmap(entry->face, FT_ENCODING_UNICODE);

    impl_->clear_caches();
    impl_->missing_fallbacks.erase(key);
    auto it = impl_->named_fonts.find(key);
    if (it != impl_->named_fonts.end() && it->second < impl_->owned_fonts.size() &&
        impl_->ref_count_slot(it->second) == 1u) {
        auto& old = impl_->owned_fonts[it->second];
        if (old && old->face) {
            FT_Done_Face(old->face);
            old->face = nullptr;
        }
        old = std::move(entry);
    } else {
        // Key is new OR currently shares an aliased slot with another family -> allocate an
        // independent slot so sibling aliases keep their existing FT_Face intact.
        const std::size_t idx = impl_->alloc_slot(std::move(entry));
        impl_->named_fonts.insert_or_assign(key, idx);
    }
    return true;
}

bool MvFontRegistry::register_font_file(std::string_view family_name,
                                        const std::string& host_path) {
    if (!is_initialized() || host_path.empty()) return false;
    std::FILE* fp = std::fopen(host_path.c_str(), "rb");
    if (!fp) return false;
    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return false;
    }
    const long sz = std::ftell(fp);
    if (sz <= 0 || static_cast<std::size_t>(sz) > kMaxFontFileBytes) {
        std::fclose(fp);
        return false;
    }
    std::rewind(fp);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    const std::size_t got = std::fread(bytes.data(), 1u, bytes.size(), fp);
    std::fclose(fp);
    if (got != bytes.size()) return false;
    return register_font_memory(family_name, std::move(bytes));
}

bool MvFontRegistry::register_font_alias(std::string_view alias_family,
                                         std::string_view target_family) {
    if (!is_initialized()) return false;
    const std::string alias_key = normalize_family_token(alias_family);
    const std::string target_key = normalize_family_token(target_family);
    if (alias_key.empty() || target_key.empty()) return false;
    auto target_it = impl_->named_fonts.find(target_key);
    if (target_it == impl_->named_fonts.end() || target_it->second >= impl_->owned_fonts.size() ||
        !impl_->owned_fonts[target_it->second] || !impl_->owned_fonts[target_it->second]->face) {
        return false;
    }
    const std::size_t target_idx = target_it->second;
    if (alias_key == target_key) return true;

    std::size_t old_idx = impl_->owned_fonts.size();
    auto existing_it = impl_->named_fonts.find(alias_key);
    if (existing_it != impl_->named_fonts.end()) {
        old_idx = existing_it->second;
    }
    impl_->clear_caches();
    impl_->missing_fallbacks.erase(alias_key);
    impl_->named_fonts.insert_or_assign(alias_key, target_idx);
    if (old_idx < impl_->owned_fonts.size() && old_idx != target_idx) {
        impl_->release_slot_if_unused(old_idx);
    }
    return true;
}

bool MvFontRegistry::register_font_from_vfs(std::string_view family_name, const vfs::RpgmvVfs& vfs,
                                            std::string_view vfs_path) {
    if (!is_initialized() || !vfs.mounted() || family_name.empty() || vfs_path.empty()) {
        return false;
    }
    std::vector<std::uint8_t> bytes;
    std::string err;
    if (!vfs.read_file(vfs_path, bytes, err) || bytes.empty() ||
        bytes.size() > kMaxFontFileBytes) {
        return false;
    }
    return register_font_memory(family_name, std::move(bytes));
}

std::size_t MvFontRegistry::register_standard_vfs_fonts(const vfs::RpgmvVfs& vfs) {
    if (!is_initialized() || !vfs.mounted()) return 0u;
    std::size_t loaded = 0u;

    // 1. Primary game font (`fonts/gamefont.css` -> `LOLITA.ttf`; 54 explicit `D_TEXT` LOLITA refs).
    if (register_font_from_vfs("GameFont", vfs, "fonts/LOLITA.ttf")) {
        ++loaded;
        (void)register_font_alias("LOLITA", "GameFont");
    }
    // 2. `setofont.ttf` (316 `D_TEXT_SETTING FONT setofont` refs).
    if (register_font_from_vfs("setofont", vfs, "fonts/setofont.ttf")) {
        ++loaded;
    }
    // 3. `cour.ttf` (34 refs / `FontLoad`).
    if (register_font_from_vfs("cour", vfs, "fonts/cour.ttf")) {
        ++loaded;
    }
    // 4. `azuki.ttf` (`FontLoad`).
    if (register_font_from_vfs("azuki", vfs, "fonts/azuki.ttf")) {
        ++loaded;
    }
    // 5. `emoir-kaku.ttf` (`FontLoad` -> `kaku`); falls back to system CJK / GameFont if absent.
    if (register_font_from_vfs("kaku", vfs, "fonts/emoir-kaku.ttf")) {
        ++loaded;
        (void)register_font_alias("emoir-kaku", "kaku");
    } else {
        register_missing_font_fallback("kaku", /*prefer_system_cjk=*/true);
    }
    return loaded;
}

void MvFontRegistry::register_missing_font_fallback(std::string_view family_name,
                                                    bool prefer_system_cjk) {
    if (!impl_) return;
    const std::string key = normalize_family_token(family_name);
    if (key.empty()) return;
    impl_->clear_caches();
    impl_->missing_fallbacks.insert_or_assign(key, prefer_system_cjk ? std::uint8_t{1u}
                                                                     : std::uint8_t{0u});
}

bool MvFontRegistry::has_font(std::string_view family_name) const {
    if (!impl_) return false;
    const std::string key = normalize_family_token(family_name);
    return !key.empty() && impl_->named_fonts.contains(key);
}

bool MvFontRegistry::has_glyph(std::string_view family, std::uint32_t codepoint,
                               bool allow_fallback) const {
    if (!is_initialized()) return false;
    if (!allow_fallback) {
        std::size_t pos = 0u;
        while (pos < family.size()) {
            std::size_t comma = family.find(',', pos);
            if (comma == std::string_view::npos) comma = family.size();
            const std::string tok = normalize_family_token(family.substr(pos, comma - pos));
            pos = (comma < family.size()) ? (comma + 1u) : family.size();
            if (tok.empty()) continue;
            if (FT_Face named = impl_->find_named_face(tok)) {
                FT_UInt gid = 0u;
                if (impl_->face_has_usable_glyph(named, codepoint, gid)) return true;
            }
        }
        return false;
    }

    if (!impl_->nintendo_ext_face && codepoint >= 0xE0E0u && codepoint <= 0xE105u) {
        return true;
    }
    FT_UInt gid = 0u;
    FT_Face face = impl_->resolve_face(family, codepoint, gid);
    return face != nullptr && gid != 0u;
}

std::size_t MvFontRegistry::loaded_face_count() const noexcept {
    if (!impl_) return 0u;
    std::size_t count = 0u;
    for (const auto& of : impl_->owned_fonts) {
        if (of && of->face) ++count;
    }
    return count;
}

bool MvFontRegistry::rasterize_glyph(std::string_view family, std::uint32_t codepoint,
                                     int pixel_size, bool bold, bool italic,
                                     RasterGlyph& out) const {
    if (!impl_) return false;
    const RasterGlyph* cached = impl_->load_or_cache_glyph(family, codepoint, pixel_size, bold,
                                                           italic);
    if (!cached) return false;
    out = *cached;
    return true;
}

const MvFontRegistry::RasterGlyph* MvFontRegistry::get_cached_glyph(
    std::string_view family, std::uint32_t codepoint, int pixel_size, bool bold,
    bool italic) const {
    if (!impl_) return nullptr;
    return impl_->load_or_cache_glyph(family, codepoint, pixel_size, bold, italic);
}

const MvFontRegistry::RasterGlyph* MvFontRegistry::get_cached_stroked_glyph(
    std::string_view family, std::uint32_t codepoint, int pixel_size, bool bold, bool italic,
    float radius) const {
    if (!impl_) return nullptr;
    return impl_->load_or_cache_stroked_glyph(family, codepoint, pixel_size, bold, italic, radius);
}

MvFontRegistry::BatchGuard::BatchGuard(const MvFontRegistry* reg) noexcept : reg_(reg) {
    if (reg_ && reg_->impl_) {
        ++reg_->impl_->batch_depth;
    }
}

MvFontRegistry::BatchGuard::~BatchGuard() {
    if (reg_ && reg_->impl_ && reg_->impl_->batch_depth > 0u) {
        --reg_->impl_->batch_depth;
        if (reg_->impl_->batch_depth == 0u) {
            if (reg_->impl_->glyph_cache.size() >= kMaxGlyphCacheEntries) {
                reg_->impl_->glyph_cache.clear();
            }
            if (reg_->impl_->stroke_cache.size() >= kMaxStrokeCacheEntries) {
                reg_->impl_->stroke_cache.clear();
            }
        }
    }
}

float MvFontRegistry::measure_text_width(std::string_view family, std::string_view utf8,
                                         int pixel_size, bool bold, bool italic) const {
    if (utf8.empty()) return 0.0f;
    if (!is_initialized()) {
        // Fallback width estimate when no font registry is initialized.
        const float px = static_cast<float>(std::clamp(pixel_size, 6, 256));
        float w = 0.0f;
        std::size_t i = 0u;
        while (i < utf8.size()) {
            const std::uint32_t cp = next_utf8_cp(utf8, i);
            if (cp == '\n' || cp == '\r') continue;
            w += (cp < 0x80u) ? (px * 0.56f) : px;
        }
        return w;
    }

    float w = 0.0f;
    std::size_t i = 0u;
    while (i < utf8.size()) {
        const std::uint32_t cp = next_utf8_cp(utf8, i);
        if (cp == '\n' || cp == '\r') continue;
        const RasterGlyph* g = impl_->load_or_cache_glyph(family, cp, pixel_size, bold, italic);
        if (g) {
            w += g->advance;
        } else {
            const float px = static_cast<float>(std::clamp(pixel_size, 6, 256));
            w += (cp < 0x80u) ? (px * 0.56f) : px;
        }
    }
    return w;
}

// ============================================================================
// CanvasGradient
// ============================================================================

void CanvasGradient::add_color_stop(float offset, rhi::Color4 color) {
    const float clamped = std::clamp(offset, 0.0f, 1.0f);
    auto pos = std::upper_bound(stops.begin(), stops.end(), clamped,
                                [](float v, const Stop& s) { return v < s.offset; });
    stops.insert(pos, Stop{clamped, color});
}

rhi::Color4 CanvasGradient::sample(float x, float y) const noexcept {
    if (stops.empty()) return rhi::Color4::rgba(0u, 0u, 0u, 0u);
    if (stops.size() == 1u) return stops[0].color;

    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float len_sq = dx * dx + dy * dy;
    const float t = (len_sq > 1e-8f) ? std::clamp(((x - x0) * dx + (y - y0) * dy) / len_sq, 0.0f, 1.0f)
                                     : 0.0f;

    if (t <= stops.front().offset) return stops.front().color;
    if (t >= stops.back().offset) return stops.back().color;

    for (std::size_t i = 0u; i + 1u < stops.size(); ++i) {
        const Stop& a = stops[i];
        const Stop& b = stops[i + 1u];
        if (t <= b.offset) {
            const float span = b.offset - a.offset;
            const float u = (span > 1e-6f) ? ((t - a.offset) / span) : 0.0f;
            const auto lerp_u8 = [u](std::uint8_t c0, std::uint8_t c1) noexcept {
                return clamp_u8_f(static_cast<float>(c0) +
                                  (static_cast<float>(c1) - static_cast<float>(c0)) * u);
            };
            return rhi::Color4::rgba(lerp_u8(a.color.r, b.color.r), lerp_u8(a.color.g, b.color.g),
                                     lerp_u8(a.color.b, b.color.b), lerp_u8(a.color.a, b.color.a));
        }
    }
    return stops.back().color;
}

// ============================================================================
// MvSurfaceView::dirty_rect_since
// ============================================================================

bool MvSurfaceView::dirty_rect_since(std::uint64_t prev_gen,
                                     MvDirtyRect& out_rect) const noexcept {
    if (prev_gen != 0u && prev_gen == dirty_gen) {
        out_rect = MvDirtyRect{};
        return true;
    }
    if (canvas && canvas->width() == width && canvas->height() == height &&
        canvas->dirty_gen() == dirty_gen) {
        return canvas->dirty_rect_since(prev_gen, out_rect);
    }
    out_rect = MvDirtyRect{0, 0, width, height};
    return false;
}

// ============================================================================
// MvCanvas2D
// ============================================================================

MvCanvas2D::MvCanvas2D(SurfaceId id, int width, int height, const MvFontRegistry* fonts,
                       const std::uint64_t* frame_epoch_source)
    : id_(id), external_epoch_(frame_epoch_source), fonts_(fonts) {
    resize(width, height);
}

void MvCanvas2D::record_dirty_rect(int x, int y, int w, int h) noexcept {
    if (w <= 0 || h <= 0 || width_ <= 0 || height_ <= 0) return;
    const int x0 = std::clamp(x, 0, width_);
    const int y0 = std::clamp(y, 0, height_);
    const int x1 = std::clamp(x + w, x0, width_);
    const int y1 = std::clamp(y + h, y0, height_);
    if (x0 >= x1 || y0 >= y1) return;

    const std::uint64_t before_gen = dirty_gen_;
    ++dirty_gen_;
    const std::uint64_t ep = effective_epoch();

    if (dirty_ring_count_ > 0u) {
        const std::size_t last_idx =
            (dirty_ring_head_ + kDirtyHistoryEpochs - 1u) % kDirtyHistoryEpochs;
        DirtyEpochEntry& cur = dirty_ring_[last_idx];
        if (cur.epoch_id == ep && !cur.full) {
            cur.gen_hi = dirty_gen_;
            if (cur.rect.empty()) {
                cur.rect = MvDirtyRect{x0, y0, x1 - x0, y1 - y0};
            } else {
                const int ux0 = std::min(cur.rect.x, x0);
                const int uy0 = std::min(cur.rect.y, y0);
                const int ux1 = std::max(cur.rect.x + cur.rect.w, x1);
                const int uy1 = std::max(cur.rect.y + cur.rect.h, y1);
                cur.rect = MvDirtyRect{ux0, uy0, ux1 - ux0, uy1 - uy0};
            }
            return;
        }
    }

    DirtyEpochEntry entry{};
    entry.epoch_id = ep;
    entry.prev_gen = before_gen;
    entry.gen_hi = dirty_gen_;
    entry.rect = MvDirtyRect{x0, y0, x1 - x0, y1 - y0};
    entry.full = false;
    dirty_ring_[dirty_ring_head_] = entry;
    dirty_ring_head_ = (dirty_ring_head_ + 1u) % kDirtyHistoryEpochs;
    if (dirty_ring_count_ < kDirtyHistoryEpochs) {
        ++dirty_ring_count_;
    }
}

void MvCanvas2D::record_dirty_full() noexcept {
    const std::uint64_t before_gen = dirty_gen_;
    ++dirty_gen_;
    const std::uint64_t ep = effective_epoch();

    // Reset ring to a single full-dirty entry for the new generation so any older consumer
    // deterministically triggers a full upload while keeping the ring ready for subsequent
    // partial epochs.
    dirty_ring_head_ = 1u;
    dirty_ring_count_ = 1u;
    dirty_ring_[0] = DirtyEpochEntry{
        ep,
        before_gen,
        dirty_gen_,
        MvDirtyRect{0, 0, width_, height_},
        true,
    };
}

bool MvCanvas2D::dirty_rect_since(std::uint64_t prev_gen,
                                  MvDirtyRect& out_rect) const noexcept {
    if (prev_gen != 0u && prev_gen == dirty_gen_) {
        out_rect = MvDirtyRect{};
        return true;
    }
    if (prev_gen == 0u || prev_gen > dirty_gen_ || dirty_ring_count_ == 0u) {
        out_rect = MvDirtyRect{0, 0, width_, height_};
        return false;
    }

    const std::size_t oldest_idx =
        (dirty_ring_head_ + kDirtyHistoryEpochs - dirty_ring_count_) % kDirtyHistoryEpochs;
    if (prev_gen < dirty_ring_[oldest_idx].prev_gen) {
        // Consumer fell behind by more than kDirtyHistoryEpochs epochs -> full upload required.
        out_rect = MvDirtyRect{0, 0, width_, height_};
        return false;
    }

    bool any = false;
    int ux0 = width_;
    int uy0 = height_;
    int ux1 = 0;
    int uy1 = 0;
    for (std::size_t i = 0u; i < dirty_ring_count_; ++i) {
        const DirtyEpochEntry& e = dirty_ring_[(oldest_idx + i) % kDirtyHistoryEpochs];
        if (e.gen_hi <= prev_gen) continue;
        if (e.full) {
            out_rect = MvDirtyRect{0, 0, width_, height_};
            return false;
        }
        if (!e.rect.empty()) {
            ux0 = std::min(ux0, e.rect.x);
            uy0 = std::min(uy0, e.rect.y);
            ux1 = std::max(ux1, e.rect.x + e.rect.w);
            uy1 = std::max(uy1, e.rect.y + e.rect.h);
            any = true;
        }
    }
    if (!any || ux0 >= ux1 || uy0 >= uy1) {
        out_rect = MvDirtyRect{};
        return true;
    }
    out_rect = MvDirtyRect{ux0, uy0, ux1 - ux0, uy1 - uy0};
    return true;
}

void MvCanvas2D::reset_state_and_path() {
    state_ = State{};
    state_stack_.clear();
    subpaths_.clear();
    pure_circle_ = PureCircle{};
}

void MvCanvas2D::expand_non_empty_bounds(int x0, int y0, int x1, int y1) noexcept {
    x0 = std::clamp(x0, 0, width_);
    y0 = std::clamp(y0, 0, height_);
    x1 = std::clamp(x1, x0, width_);
    y1 = std::clamp(y1, y0, height_);
    if (x0 >= x1 || y0 >= y1) return;
    if (non_empty_bounds_.empty()) {
        non_empty_bounds_ = MvDirtyRect{x0, y0, x1 - x0, y1 - y0};
        return;
    }
    const int ux0 = std::min(non_empty_bounds_.x, x0);
    const int uy0 = std::min(non_empty_bounds_.y, y0);
    const int ux1 = std::max(non_empty_bounds_.x + non_empty_bounds_.w, x1);
    const int uy1 = std::max(non_empty_bounds_.y + non_empty_bounds_.h, y1);
    non_empty_bounds_ = MvDirtyRect{ux0, uy0, ux1 - ux0, uy1 - uy0};
}

void MvCanvas2D::ensure_mutable_rgba() {
    if (shared_ro_image_) {
        rgba_ = shared_ro_image_->rgba;
        shared_ro_image_.reset();
    }
}

void MvCanvas2D::scan_non_empty_bounds() noexcept {
    non_empty_bounds_ = MvDirtyRect{};
    const auto& px = pixels();
    if (width_ <= 0 || height_ <= 0 || px.empty()) return;
    const std::size_t row_bytes = static_cast<std::size_t>(width_) * 4u;
    int min_x = width_;
    int min_y = height_;
    int max_x = -1;
    int max_y = -1;
    const std::uint8_t* base = px.data();
    for (int y = 0; y < height_; ++y) {
        const std::uint8_t* row = base + static_cast<std::size_t>(y) * row_bytes;
        int first = -1;
        for (int x = 0; x < width_; ++x) {
            if (row[static_cast<std::size_t>(x) * 4u + 3u] != 0u) {
                first = x;
                break;
            }
        }
        if (first < 0) continue;
        if (y < min_y) min_y = y;
        max_y = y;
        if (first < min_x) min_x = first;
        for (int x = width_ - 1; x >= first; --x) {
            if (row[static_cast<std::size_t>(x) * 4u + 3u] != 0u) {
                if (x > max_x) max_x = x;
                break;
            }
        }
    }
    if (max_x >= min_x && max_y >= min_y) {
        non_empty_bounds_ = MvDirtyRect{min_x, min_y, max_x - min_x + 1, max_y - min_y + 1};
    }
}

void MvCanvas2D::resize(int width, int height) {
    shared_ro_image_.reset();
    width_ = std::clamp(width, 1, kMaxCanvasDim);
    height_ = std::clamp(height, 1, kMaxCanvasDim);
    rgba_.assign(static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * 4u, 0u);
    non_empty_bounds_ = MvDirtyRect{};
    reset_state_and_path();
    record_dirty_full();
}

void MvCanvas2D::assign_image(vfs::RgbaImage&& img) {
    shared_ro_image_.reset();
    const std::size_t expected =
        (img.width > 0 && img.height > 0 && img.width <= kMaxCanvasDim &&
         img.height <= kMaxCanvasDim)
            ? static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height) * 4u
            : 0u;
    if (expected == 0u || img.rgba.size() != expected) {
        resize(1, 1);
        return;
    }
    const bool has_nb = img.has_non_empty_bounds;
    const vfs::ImageBounds nb = img.non_empty_bounds;
    width_ = img.width;
    height_ = img.height;
    rgba_ = std::move(img.rgba);
    state_.clip_enabled = false;
    if (has_nb) {
        if (nb.empty()) {
            non_empty_bounds_ = MvDirtyRect{};
        } else {
            const int x0 = std::clamp(nb.x, 0, width_);
            const int y0 = std::clamp(nb.y, 0, height_);
            const int x1 = std::clamp(nb.x + nb.w, x0, width_);
            const int y1 = std::clamp(nb.y + nb.h, y0, height_);
            non_empty_bounds_ = (x0 < x1 && y0 < y1) ? MvDirtyRect{x0, y0, x1 - x0, y1 - y0}
                                                     : MvDirtyRect{};
        }
    } else {
        scan_non_empty_bounds();
    }
    record_dirty_full();
}

void MvCanvas2D::assign_image_copy(const vfs::RgbaImage& img) {
    vfs::RgbaImage copy = img;
    assign_image(std::move(copy));
}

void MvCanvas2D::assign_image_shared(std::shared_ptr<const vfs::RgbaImage> img) {
    const std::size_t expected =
        (img && img->width > 0 && img->height > 0 && img->width <= kMaxCanvasDim &&
         img->height <= kMaxCanvasDim)
            ? static_cast<std::size_t>(img->width) * static_cast<std::size_t>(img->height) * 4u
            : 0u;
    if (expected == 0u || img->rgba.size() != expected) {
        resize(1, 1);
        return;
    }
    const bool has_nb = img->has_non_empty_bounds;
    const vfs::ImageBounds nb = img->non_empty_bounds;
    width_ = img->width;
    height_ = img->height;
    rgba_.clear();
    rgba_.shrink_to_fit();
    shared_ro_image_ = std::move(img);
    state_.clip_enabled = false;
    if (has_nb) {
        if (nb.empty()) {
            non_empty_bounds_ = MvDirtyRect{};
        } else {
            const int x0 = std::clamp(nb.x, 0, width_);
            const int y0 = std::clamp(nb.y, 0, height_);
            const int x1 = std::clamp(nb.x + nb.w, x0, width_);
            const int y1 = std::clamp(nb.y + nb.h, y0, height_);
            non_empty_bounds_ = (x0 < x1 && y0 < y1) ? MvDirtyRect{x0, y0, x1 - x0, y1 - y0}
                                                     : MvDirtyRect{};
        }
    } else {
        scan_non_empty_bounds();
    }
    record_dirty_full();
}

bool MvCanvas2D::parse_css_color(std::string_view css, rhi::Color4& out) noexcept {
    css = trim_ascii(css);
    if (css.empty()) return false;

    // 1. Hex notations: #rgb, #rgba, #rrggbb, #rrggbbaa
    if (css.front() == '#') {
        const std::string_view h = css.substr(1u);
        if (h.size() == 3u || h.size() == 4u) {
            const int r = hex_nibble(h[0]);
            const int g = hex_nibble(h[1]);
            const int b = hex_nibble(h[2]);
            const int a = (h.size() == 4u) ? hex_nibble(h[3]) : 15;
            if (r < 0 || g < 0 || b < 0 || a < 0) return false;
            out = rhi::Color4::rgba(static_cast<std::uint8_t>(r * 17),
                                    static_cast<std::uint8_t>(g * 17),
                                    static_cast<std::uint8_t>(b * 17),
                                    static_cast<std::uint8_t>(a * 17));
            return true;
        }
        if (h.size() == 6u || h.size() == 8u) {
            auto byte_at = [&](std::size_t off) noexcept -> int {
                const int hi = hex_nibble(h[off]);
                const int lo = hex_nibble(h[off + 1u]);
                return (hi < 0 || lo < 0) ? -1 : ((hi << 4) | lo);
            };
            const int r = byte_at(0u);
            const int g = byte_at(2u);
            const int b = byte_at(4u);
            const int a = (h.size() == 8u) ? byte_at(6u) : 255;
            if (r < 0 || g < 0 || b < 0 || a < 0) return false;
            out = rhi::Color4::rgba(static_cast<std::uint8_t>(r), static_cast<std::uint8_t>(g),
                                    static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(a));
            return true;
        }
        return false;
    }

    // 2. Functional rgb(...) / rgba(...) / hsl(...) / hsla(...)
    const std::size_t lp = css.find('(');
    if (lp != std::string_view::npos && css.back() == ')') {
        const std::string_view fn = trim_ascii(css.substr(0u, lp));
        const std::string_view body = trim_ascii(css.substr(lp + 1u, css.size() - lp - 2u));

        // Tokenize by commas, spaces, or '/' (supports CSS3 & CSS4 syntax).
        std::string_view toks[4]{};
        std::size_t ntoks = 0u;
        std::size_t i = 0u;
        while (i < body.size()) {
            while (i < body.size() && (body[i] == ' ' || body[i] == '\t' || body[i] == ',' ||
                                       body[i] == '/')) {
                ++i;
            }
            if (i >= body.size()) break;
            const std::size_t start = i;
            while (i < body.size() && body[i] != ' ' && body[i] != '\t' && body[i] != ',' &&
                   body[i] != '/') {
                ++i;
            }
            if (ntoks >= 4u) return false;
            toks[ntoks++] = body.substr(start, i - start);
        }

        if (iequals_ascii(fn, "rgb") || iequals_ascii(fn, "rgba")) {
            if (ntoks != 3u && ntoks != 4u) return false;
            float vals[4]{0.0f, 0.0f, 0.0f, 1.0f};
            bool pct[4]{false, false, false, false};
            for (std::size_t k = 0u; k < ntoks; ++k) {
                if (!parse_float_token(toks[k], vals[k], pct[k])) return false;
            }
            const auto ch = [](float v, bool is_pct) noexcept {
                return clamp_u8_f(is_pct ? (v * 2.55f) : v);
            };
            const float af = pct[3] ? (vals[3] * 0.01f) : vals[3];
            out = rhi::Color4::rgba(ch(vals[0], pct[0]), ch(vals[1], pct[1]), ch(vals[2], pct[2]),
                                    clamp_u8_f(std::clamp(af, 0.0f, 1.0f) * 255.0f));
            return true;
        }

        if (iequals_ascii(fn, "hsl") || iequals_ascii(fn, "hsla")) {
            if (ntoks != 3u && ntoks != 4u) return false;
            float vals[4]{0.0f, 0.0f, 0.0f, 1.0f};
            bool pct[4]{false, false, false, false};
            for (std::size_t k = 0u; k < ntoks; ++k) {
                if (!parse_float_token(toks[k], vals[k], pct[k])) return false;
            }
            float h = std::fmod(vals[0], 360.0f);
            if (h < 0.0f) h += 360.0f;
            const float s = std::clamp(pct[1] ? vals[1] * 0.01f : vals[1], 0.0f, 1.0f);
            const float l = std::clamp(pct[2] ? vals[2] * 0.01f : vals[2], 0.0f, 1.0f);
            const float af = std::clamp(pct[3] ? vals[3] * 0.01f : vals[3], 0.0f, 1.0f);
            const float c = (1.0f - std::fabs(2.0f * l - 1.0f)) * s;
            const float x = c * (1.0f - std::fabs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
            const float m = l - c * 0.5f;
            float rr = 0.0f, gg = 0.0f, bb = 0.0f;
            if (h < 60.0f) { rr = c; gg = x; }
            else if (h < 120.0f) { rr = x; gg = c; }
            else if (h < 180.0f) { gg = c; bb = x; }
            else if (h < 240.0f) { gg = x; bb = c; }
            else if (h < 300.0f) { rr = x; bb = c; }
            else { rr = c; bb = x; }
            out = rhi::Color4::rgba(clamp_u8_f((rr + m) * 255.0f), clamp_u8_f((gg + m) * 255.0f),
                                    clamp_u8_f((bb + m) * 255.0f), clamp_u8_f(af * 255.0f));
            return true;
        }
        return false;
    }

    // 3. Common CSS named colors
    struct NamedColor {
        const char* name;
        rhi::Color4 col;
    };
    static constexpr NamedColor kNamed[] = {
        {"transparent", {0, 0, 0, 0}},       {"black", {0, 0, 0, 255}},
        {"white", {255, 255, 255, 255}},     {"red", {255, 0, 0, 255}},
        {"green", {0, 128, 0, 255}},         {"lime", {0, 255, 0, 255}},
        {"blue", {0, 0, 255, 255}},          {"yellow", {255, 255, 0, 255}},
        {"cyan", {0, 255, 255, 255}},        {"aqua", {0, 255, 255, 255}},
        {"magenta", {255, 0, 255, 255}},     {"fuchsia", {255, 0, 255, 255}},
        {"gray", {128, 128, 128, 255}},      {"grey", {128, 128, 128, 255}},
        {"darkgray", {169, 169, 169, 255}},  {"darkgrey", {169, 169, 169, 255}},
        {"lightgray", {211, 211, 211, 255}}, {"lightgrey", {211, 211, 211, 255}},
        {"silver", {192, 192, 192, 255}},    {"orange", {255, 165, 0, 255}},
        {"purple", {128, 0, 128, 255}},      {"pink", {255, 192, 203, 255}},
        {"brown", {165, 42, 42, 255}},       {"navy", {0, 0, 128, 255}},
        {"teal", {0, 128, 128, 255}},        {"olive", {128, 128, 0, 255}},
        {"maroon", {128, 0, 0, 255}},        {"gold", {255, 215, 0, 255}},
        {"darkblue", {0, 0, 139, 255}},      {"darkgreen", {0, 100, 0, 255}},
        {"darkred", {139, 0, 0, 255}},       {"lightblue", {173, 216, 230, 255}},
        {"lightgreen", {144, 238, 144, 255}}, {"skyblue", {135, 206, 235, 255}},
        {"violet", {238, 130, 238, 255}},    {"indigo", {75, 0, 130, 255}},
        {"ivory", {255, 255, 240, 255}},     {"beige", {245, 245, 220, 255}},
        {"khaki", {240, 230, 140, 255}},     {"coral", {255, 127, 80, 255}},
        {"salmon", {250, 128, 114, 255}},    {"crimson", {220, 20, 60, 255}},
        {"tomato", {255, 99, 71, 255}},      {"turquoise", {64, 224, 208, 255}},
        {"wheat", {245, 222, 179, 255}},     {"snow", {255, 250, 250, 255}},
    };
    for (const NamedColor& nc : kNamed) {
        if (iequals_ascii(css, nc.name)) {
            out = nc.col;
            return true;
        }
    }
    return false;
}

void MvCanvas2D::parse_css_font(std::string_view css, int& out_px, bool& out_bold,
                                bool& out_italic, std::string& out_family) {
    out_px = 16;
    out_bold = false;
    out_italic = false;
    out_family = "GameFont";

    css = trim_ascii(css);
    if (css.empty()) return;

    // Scan whitespace-delimited tokens until we find the size token (`28px`, `15pt`, `20px/1.2`).
    std::size_t pos = 0u;
    std::size_t family_start = std::string_view::npos;
    while (pos < css.size()) {
        while (pos < css.size() && (css[pos] == ' ' || css[pos] == '\t')) ++pos;
        if (pos >= css.size()) break;
        const std::size_t tok_start = pos;
        while (pos < css.size() && css[pos] != ' ' && css[pos] != '\t') ++pos;
        const std::string_view tok = css.substr(tok_start, pos - tok_start);

        // Strip optional `/line-height` suffix before unit check.
        const std::size_t slash = tok.find('/');
        const std::string_view size_part = (slash == std::string_view::npos) ? tok : tok.substr(0u, slash);

        auto try_unit = [&](std::string_view suffix, float scale) -> bool {
            if (size_part.size() <= suffix.size()) return false;
            const std::string_view tail = size_part.substr(size_part.size() - suffix.size());
            if (!iequals_ascii(tail, suffix)) return false;
            float v = 0.0f;
            bool is_pct = false;
            if (!parse_float_token(size_part.substr(0u, size_part.size() - suffix.size()), v,
                                   is_pct) ||
                is_pct || !(v > 0.0f)) {
                return false;
            }
            out_px = std::clamp(static_cast<int>(std::lround(v * scale)), 6, 256);
            return true;
        };

        if (try_unit("px", 1.0f) || try_unit("pt", 4.0f / 3.0f) || try_unit("em", 16.0f) ||
            try_unit("rem", 16.0f)) {
            family_start = pos;
            break;
        }

        if (iequals_ascii(tok, "italic") || iequals_ascii(tok, "oblique")) {
            out_italic = true;
        } else if (iequals_ascii(tok, "bold") || iequals_ascii(tok, "bolder")) {
            out_bold = true;
        } else {
            float weight = 0.0f;
            bool pct = false;
            if (parse_float_token(tok, weight, pct) && !pct && weight >= 600.0f) {
                out_bold = true;
            }
        }
    }

    if (family_start != std::string_view::npos) {
        std::string_view fam = trim_ascii(css.substr(family_start));
        if (!fam.empty()) {
            // Strip surrounding quotes if single-family string.
            if (fam.find(',') == std::string_view::npos && fam.size() >= 2u &&
                ((fam.front() == '"' && fam.back() == '"') ||
                 (fam.front() == '\'' && fam.back() == '\''))) {
                fam.remove_prefix(1u);
                fam.remove_suffix(1u);
                fam = trim_ascii(fam);
            }
            if (!fam.empty()) out_family = std::string(fam);
        }
    }
}

void MvCanvas2D::save() {
    if (state_stack_.size() < kMaxStateStackDepth) {
        state_stack_.push_back(state_);
    }
}

void MvCanvas2D::restore() {
    if (!state_stack_.empty()) {
        state_ = std::move(state_stack_.back());
        state_stack_.pop_back();
    }
}

void MvCanvas2D::set_global_alpha(float a) noexcept {
    if (std::isfinite(a) && a >= 0.0f && a <= 1.0f) {
        state_.global_alpha = a;
    }
}

void MvCanvas2D::set_composite_op(CompositeOp op) noexcept { state_.composite = op; }

void MvCanvas2D::set_composite_op(std::string_view css_name) noexcept {
    css_name = trim_ascii(css_name);
    if (iequals_ascii(css_name, "source-over")) state_.composite = CompositeOp::SourceOver;
    else if (iequals_ascii(css_name, "copy")) state_.composite = CompositeOp::Copy;
    else if (iequals_ascii(css_name, "lighter")) state_.composite = CompositeOp::Lighter;
    else if (iequals_ascii(css_name, "difference")) state_.composite = CompositeOp::Difference;
    else if (iequals_ascii(css_name, "saturation")) state_.composite = CompositeOp::Saturation;
    else if (iequals_ascii(css_name, "source-atop")) state_.composite = CompositeOp::SourceAtop;
    else if (iequals_ascii(css_name, "destination-in")) state_.composite = CompositeOp::DestinationIn;
}

void MvCanvas2D::set_transform(float a, float b, float c, float d, float e, float f) noexcept {
    if (std::isfinite(a) && std::isfinite(b) && std::isfinite(c) && std::isfinite(d) &&
        std::isfinite(e) && std::isfinite(f)) {
        state_.mat[0] = a;
        state_.mat[1] = b;
        state_.mat[2] = c;
        state_.mat[3] = d;
        state_.mat[4] = e;
        state_.mat[5] = f;
    }
}

void MvCanvas2D::set_fill_color(rhi::Color4 c) noexcept {
    state_.fill_style.is_gradient = false;
    state_.fill_style.color = c;
}

void MvCanvas2D::set_fill_color_css(std::string_view css) {
    rhi::Color4 c{};
    if (parse_css_color(css, c)) set_fill_color(c);
}

void MvCanvas2D::set_fill_gradient(CanvasGradient grad) {
    state_.fill_style.is_gradient = true;
    state_.fill_style.gradient = std::move(grad);
}

void MvCanvas2D::set_stroke_color(rhi::Color4 c) noexcept {
    state_.stroke_style.is_gradient = false;
    state_.stroke_style.color = c;
}

void MvCanvas2D::set_stroke_color_css(std::string_view css) {
    rhi::Color4 c{};
    if (parse_css_color(css, c)) set_stroke_color(c);
}

void MvCanvas2D::set_line_width(float w) noexcept {
    if (std::isfinite(w) && w >= 0.0f) {
        state_.line_width = w;
    }
}

void MvCanvas2D::set_font_css(std::string_view css) {
    parse_css_font(css, state_.font_px, state_.font_bold, state_.font_italic, state_.font_family);
}

void MvCanvas2D::set_text_align(TextAlign a) noexcept { state_.text_align = a; }

void MvCanvas2D::set_text_align(std::string_view css) noexcept {
    css = trim_ascii(css);
    if (iequals_ascii(css, "center")) state_.text_align = TextAlign::Center;
    else if (iequals_ascii(css, "right") || iequals_ascii(css, "end")) state_.text_align = TextAlign::Right;
    else if (iequals_ascii(css, "left") || iequals_ascii(css, "start")) state_.text_align = TextAlign::Left;
}

void MvCanvas2D::set_text_baseline(TextBaseline b) noexcept { state_.text_baseline = b; }

void MvCanvas2D::set_text_baseline(std::string_view css) noexcept {
    css = trim_ascii(css);
    if (iequals_ascii(css, "top") || iequals_ascii(css, "hanging")) state_.text_baseline = TextBaseline::Top;
    else if (iequals_ascii(css, "middle")) state_.text_baseline = TextBaseline::Middle;
    else if (iequals_ascii(css, "bottom") || iequals_ascii(css, "ideographic")) state_.text_baseline = TextBaseline::Bottom;
    else if (iequals_ascii(css, "alphabetic")) state_.text_baseline = TextBaseline::Alphabetic;
}

void MvCanvas2D::transform_pt(float x, float y, float& out_x, float& out_y) const noexcept {
    out_x = state_.mat[0] * x + state_.mat[2] * y + state_.mat[4];
    out_y = state_.mat[1] * x + state_.mat[3] * y + state_.mat[5];
}

bool MvCanvas2D::is_identity_or_translate() const noexcept {
    return state_.mat[0] == 1.0f && state_.mat[1] == 0.0f && state_.mat[2] == 0.0f &&
           state_.mat[3] == 1.0f;
}

void MvCanvas2D::compute_clipped_bounds(int& out_x0, int& out_y0, int& out_x1,
                                        int& out_y1) const noexcept {
    out_x0 = 0;
    out_y0 = 0;
    out_x1 = width_;
    out_y1 = height_;
    if (state_.clip_enabled) {
        out_x0 = std::clamp(static_cast<int>(std::floor(state_.clip_rect.x)), 0, width_);
        out_y0 = std::clamp(static_cast<int>(std::floor(state_.clip_rect.y)), 0, height_);
        out_x1 = std::clamp(
            static_cast<int>(std::ceil(state_.clip_rect.x + state_.clip_rect.w)), out_x0, width_);
        out_y1 = std::clamp(
            static_cast<int>(std::ceil(state_.clip_rect.y + state_.clip_rect.h)), out_y0, height_);
    }
}

rhi::Color4 MvCanvas2D::eval_paint(const CanvasPaintStyle& style, float x, float y) const noexcept {
    if (!style.is_gradient) return style.color;
    return style.gradient.sample(x, y);
}

void MvCanvas2D::blend_pixel_unchecked(int x, int y, float sr, float sg, float sb,
                                       float sa) noexcept {
    const float a_src = std::clamp(sa * state_.global_alpha, 0.0f, 1.0f);
    std::uint8_t* dst =
        rgba_.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(width_) +
                        static_cast<std::size_t>(x)) *
                           4u;

    if (state_.composite == CompositeOp::Copy) {
        if (a_src <= 1e-6f) {
            dst[0] = dst[1] = dst[2] = dst[3] = 0u;
        } else {
            dst[0] = clamp_u8_f(sr * 255.0f);
            dst[1] = clamp_u8_f(sg * 255.0f);
            dst[2] = clamp_u8_f(sb * 255.0f);
            dst[3] = clamp_u8_f(a_src * 255.0f);
        }
        return;
    }

    if (state_.composite == CompositeOp::DestinationIn) {
        const float da = static_cast<float>(dst[3]) / 255.0f;
        const float oa = da * a_src;
        if (oa <= 1e-6f) {
            dst[0] = dst[1] = dst[2] = dst[3] = 0u;
        } else {
            dst[3] = clamp_u8_f(oa * 255.0f);
        }
        return;
    }

    if (a_src <= 1e-6f) return;

    const float dr = static_cast<float>(dst[0]) / 255.0f;
    const float dg = static_cast<float>(dst[1]) / 255.0f;
    const float db = static_cast<float>(dst[2]) / 255.0f;
    const float da = static_cast<float>(dst[3]) / 255.0f;

    float out_r = 0.0f;
    float out_g = 0.0f;
    float out_b = 0.0f;
    float out_a = 0.0f;

    switch (state_.composite) {
    case CompositeOp::SourceOver: {
        out_a = a_src + da * (1.0f - a_src);
        if (out_a > 1e-6f) {
            const float inv = 1.0f / out_a;
            const float inv_sa = da * (1.0f - a_src);
            out_r = (sr * a_src + dr * inv_sa) * inv;
            out_g = (sg * a_src + dg * inv_sa) * inv;
            out_b = (sb * a_src + db * inv_sa) * inv;
        }
        break;
    }
    case CompositeOp::Lighter: {
        out_a = std::min(1.0f, a_src + da);
        if (out_a > 1e-6f) {
            const float inv = 1.0f / out_a;
            out_r = std::min(1.0f, sr * a_src + dr * da) * inv;
            out_g = std::min(1.0f, sg * a_src + dg * da) * inv;
            out_b = std::min(1.0f, sb * a_src + db * da) * inv;
        }
        break;
    }
    case CompositeOp::Difference: {
        out_a = a_src + da * (1.0f - a_src);
        if (out_a > 1e-6f) {
            const float br = std::fabs(dr - sr);
            const float bg = std::fabs(dg - sg);
            const float bb = std::fabs(db - sb);
            const float w_d = (1.0f - a_src) * da;
            const float w_s = (1.0f - da) * a_src;
            const float w_b = a_src * da;
            const float inv = 1.0f / out_a;
            out_r = (w_d * dr + w_s * sr + w_b * br) * inv;
            out_g = (w_d * dg + w_s * sg + w_b * bg) * inv;
            out_b = (w_d * db + w_s * sb + w_b * bb) * inv;
        }
        break;
    }
    case CompositeOp::Saturation: {
        out_a = a_src + da * (1.0f - a_src);
        if (out_a > 1e-6f) {
            const RgbF cb{dr, dg, db};
            const RgbF cs{sr, sg, sb};
            const RgbF bcol = w3c_set_lum(w3c_set_sat(cb, w3c_sat(cs)), w3c_lum(cb));
            const float w_d = (1.0f - a_src) * da;
            const float w_s = (1.0f - da) * a_src;
            const float w_b = a_src * da;
            const float inv = 1.0f / out_a;
            out_r = (w_d * dr + w_s * sr + w_b * bcol.r) * inv;
            out_g = (w_d * dg + w_s * sg + w_b * bcol.g) * inv;
            out_b = (w_d * db + w_s * sb + w_b * bcol.b) * inv;
        }
        break;
    }
    case CompositeOp::SourceAtop: {
        out_a = da;
        if (out_a > 1e-6f) {
            out_r = sr * a_src + dr * (1.0f - a_src);
            out_g = sg * a_src + dg * (1.0f - a_src);
            out_b = sb * a_src + db * (1.0f - a_src);
        }
        break;
    }
    case CompositeOp::Copy:
    case CompositeOp::DestinationIn:
        break;
    }

    dst[0] = clamp_u8_f(out_r * 255.0f);
    dst[1] = clamp_u8_f(out_g * 255.0f);
    dst[2] = clamp_u8_f(out_b * 255.0f);
    dst[3] = clamp_u8_f(out_a * 255.0f);
}

void MvCanvas2D::clear_rect(float x, float y, float w, float h) {
    if (w == 0.0f || h == 0.0f) return;
    if (w < 0.0f) { x += w; w = -w; }
    if (h < 0.0f) { y += h; h = -h; }

    float xs[4], ys[4];
    transform_pt(x, y, xs[0], ys[0]);
    transform_pt(x + w, y, xs[1], ys[1]);
    transform_pt(x + w, y + h, xs[2], ys[2]);
    transform_pt(x, y + h, xs[3], ys[3]);
    const float min_x = std::min({xs[0], xs[1], xs[2], xs[3]});
    const float max_x = std::max({xs[0], xs[1], xs[2], xs[3]});
    const float min_y = std::min({ys[0], ys[1], ys[2], ys[3]});
    const float max_y = std::max({ys[0], ys[1], ys[2], ys[3]});

    int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
    compute_clipped_bounds(cx0, cy0, cx1, cy1);
    const int ix0 = std::max(cx0, static_cast<int>(std::floor(min_x)));
    const int iy0 = std::max(cy0, static_cast<int>(std::floor(min_y)));
    const int ix1 = std::min(cx1, static_cast<int>(std::ceil(max_x)));
    const int iy1 = std::min(cy1, static_cast<int>(std::ceil(max_y)));
    if (ix0 >= ix1 || iy0 >= iy1) return;

    // Fast no-op when canvas has no non-empty pixels or clear rect misses non_empty_bounds_.
    if (non_empty_bounds_.empty()) return;
    const int nb_x0 = non_empty_bounds_.x;
    const int nb_y0 = non_empty_bounds_.y;
    const int nb_x1 = nb_x0 + non_empty_bounds_.w;
    const int nb_y1 = nb_y0 + non_empty_bounds_.h;
    const int qx0 = std::max(ix0, nb_x0);
    const int qy0 = std::max(iy0, nb_y0);
    const int qx1 = std::min(ix1, nb_x1);
    const int qy1 = std::min(iy1, nb_y1);
    if (qx0 >= qx1 || qy0 >= qy1) return;

    ensure_mutable_rgba();
    const std::size_t row_bytes = static_cast<std::size_t>(qx1 - qx0) * 4u;
    for (int py = qy0; py < qy1; ++py) {
        std::memset(rgba_.data() + (static_cast<std::size_t>(py) * static_cast<std::size_t>(width_) +
                                    static_cast<std::size_t>(qx0)) *
                                       4u,
                    0, row_bytes);
    }
    if (ix0 <= nb_x0 && iy0 <= nb_y0 && ix1 >= nb_x1 && iy1 >= nb_y1) {
        non_empty_bounds_ = MvDirtyRect{};
    }
    record_dirty_rect(qx0, qy0, qx1 - qx0, qy1 - qy0);
}

void MvCanvas2D::fill_rect(float x, float y, float w, float h) {
    if (w == 0.0f || h == 0.0f) return;
    if (w < 0.0f) { x += w; w = -w; }
    if (h < 0.0f) { y += h; h = -h; }

    int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
    compute_clipped_bounds(cx0, cy0, cx1, cy1);
    if (cx0 >= cx1 || cy0 >= cy1) return;
    ensure_mutable_rgba();

    if (is_identity_or_translate()) {
        const float tx = state_.mat[4];
        const float ty = state_.mat[5];
        const int ix0 = std::max(cx0, static_cast<int>(std::floor(x + tx)));
        const int iy0 = std::max(cy0, static_cast<int>(std::floor(y + ty)));
        const int ix1 = std::min(cx1, static_cast<int>(std::ceil(x + w + tx)));
        const int iy1 = std::min(cy1, static_cast<int>(std::ceil(y + h + ty)));
        if (ix0 >= ix1 || iy0 >= iy1) return;

        for (int py = iy0; py < iy1; ++py) {
            const float ly = static_cast<float>(py) + 0.5f - ty;
            for (int px = ix0; px < ix1; ++px) {
                const float lx = static_cast<float>(px) + 0.5f - tx;
                const rhi::Color4 col = eval_paint(state_.fill_style, lx, ly);
                blend_pixel_unchecked(px, py, col.r / 255.0f, col.g / 255.0f, col.b / 255.0f,
                                      col.a / 255.0f);
            }
        }
        expand_non_empty_bounds(ix0, iy0, ix1, iy1);
        record_dirty_rect(ix0, iy0, ix1 - ix0, iy1 - iy0);
        return;
    }

    // General transformed rectangle via inverse affine mapping.
    const float det = state_.mat[0] * state_.mat[3] - state_.mat[1] * state_.mat[2];
    if (std::fabs(det) < 1e-8f) return;
    const float inv_det = 1.0f / det;
    float xs[4], ys[4];
    transform_pt(x, y, xs[0], ys[0]);
    transform_pt(x + w, y, xs[1], ys[1]);
    transform_pt(x + w, y + h, xs[2], ys[2]);
    transform_pt(x, y + h, xs[3], ys[3]);
    const int ix0 = std::max(cx0, static_cast<int>(std::floor(std::min({xs[0], xs[1], xs[2], xs[3]}))));
    const int iy0 = std::max(cy0, static_cast<int>(std::floor(std::min({ys[0], ys[1], ys[2], ys[3]}))));
    const int ix1 = std::min(cx1, static_cast<int>(std::ceil(std::max({xs[0], xs[1], xs[2], xs[3]}))));
    const int iy1 = std::min(cy1, static_cast<int>(std::ceil(std::max({ys[0], ys[1], ys[2], ys[3]}))));
    if (ix0 >= ix1 || iy0 >= iy1) return;

    for (int py = iy0; py < iy1; ++py) {
        const float dy = static_cast<float>(py) + 0.5f - state_.mat[5];
        for (int px = ix0; px < ix1; ++px) {
            const float dx = static_cast<float>(px) + 0.5f - state_.mat[4];
            const float lx = (state_.mat[3] * dx - state_.mat[2] * dy) * inv_det;
            const float ly = (-state_.mat[1] * dx + state_.mat[0] * dy) * inv_det;
            if (lx >= x && lx <= x + w && ly >= y && ly <= y + h) {
                const rhi::Color4 col = eval_paint(state_.fill_style, lx, ly);
                blend_pixel_unchecked(px, py, col.r / 255.0f, col.g / 255.0f, col.b / 255.0f,
                                      col.a / 255.0f);
            }
        }
    }
    expand_non_empty_bounds(ix0, iy0, ix1, iy1);
    record_dirty_rect(ix0, iy0, ix1 - ix0, iy1 - iy0);
}

void MvCanvas2D::stroke_rect(float x, float y, float w, float h) {
    if ((w == 0.0f && h == 0.0f) || state_.line_width <= 0.0f) return;
    ensure_mutable_rgba();
    std::vector<Subpath> rect_path;
    Subpath sp{};
    sp.closed = true;
    float px = 0.0f, py = 0.0f;
    transform_pt(x, y, px, py);
    sp.pts.push_back({px, py});
    transform_pt(x + w, y, px, py);
    sp.pts.push_back({px, py});
    transform_pt(x + w, y + h, px, py);
    sp.pts.push_back({px, py});
    transform_pt(x, y + h, px, py);
    sp.pts.push_back({px, py});
    rect_path.push_back(std::move(sp));
    stroke_subpaths(rect_path);
}

void MvCanvas2D::begin_path() {
    subpaths_.clear();
    pure_circle_ = PureCircle{};
}

void MvCanvas2D::close_path() {
    if (!subpaths_.empty() && !subpaths_.back().pts.empty()) {
        subpaths_.back().closed = true;
    }
}

void MvCanvas2D::move_to(float x, float y) {
    float tx = 0.0f, ty = 0.0f;
    transform_pt(x, y, tx, ty);
    Subpath sp{};
    sp.pts.push_back({tx, ty});
    subpaths_.push_back(std::move(sp));
    pure_circle_.valid = false;
}

void MvCanvas2D::line_to(float x, float y) {
    float tx = 0.0f, ty = 0.0f;
    transform_pt(x, y, tx, ty);
    if (subpaths_.empty()) {
        Subpath sp{};
        sp.pts.push_back({tx, ty});
        subpaths_.push_back(std::move(sp));
    } else {
        subpaths_.back().pts.push_back({tx, ty});
    }
    pure_circle_.valid = false;
}

void MvCanvas2D::rect(float x, float y, float w, float h) {
    Subpath sp{};
    sp.closed = true;
    float tx = 0.0f, ty = 0.0f;
    transform_pt(x, y, tx, ty);
    sp.pts.push_back({tx, ty});
    transform_pt(x + w, y, tx, ty);
    sp.pts.push_back({tx, ty});
    transform_pt(x + w, y + h, tx, ty);
    sp.pts.push_back({tx, ty});
    transform_pt(x, y + h, tx, ty);
    sp.pts.push_back({tx, ty});
    subpaths_.push_back(std::move(sp));
    pure_circle_.valid = false;
}

void MvCanvas2D::arc(float cx, float cy, float r, float start_rad, float end_rad, bool ccw) {
    if (!(r >= 0.0f) || !std::isfinite(r)) return;
    float sweep = end_rad - start_rad;
    const bool full_circle = std::fabs(sweep) >= (kTwoPi - 1e-4f);
    if (full_circle) {
        sweep = ccw ? -kTwoPi : kTwoPi;
    } else {
        if (!ccw && sweep < 0.0f) sweep = std::fmod(sweep, kTwoPi) + kTwoPi;
        else if (ccw && sweep > 0.0f) sweep = std::fmod(sweep, kTwoPi) - kTwoPi;
    }

    const bool can_be_pure_circle =
        subpaths_.empty() && full_circle && is_identity_or_translate() && r > 0.0f;
    if (can_be_pure_circle) {
        pure_circle_.valid = true;
        transform_pt(cx, cy, pure_circle_.cx, pure_circle_.cy);
        pure_circle_.r = r;
    } else {
        pure_circle_.valid = false;
    }

    const int segs = std::clamp(
        static_cast<int>(std::ceil(std::fabs(sweep) * std::max(r, 8.0f) * 0.5f)), 16, 256);
    if (subpaths_.empty()) {
        subpaths_.push_back(Subpath{});
    }
    Subpath& sp = subpaths_.back();
    sp.pts.reserve(sp.pts.size() + static_cast<std::size_t>(segs) + 1u);
    for (int i = 0; i <= segs; ++i) {
        const float ang = start_rad + sweep * (static_cast<float>(i) / static_cast<float>(segs));
        float tx = 0.0f, ty = 0.0f;
        transform_pt(cx + r * std::cos(ang), cy + r * std::sin(ang), tx, ty);
        sp.pts.push_back({tx, ty});
    }
    if (full_circle) sp.closed = true;
}

void MvCanvas2D::clip() {
    if (subpaths_.empty()) return;
    bool have = false;
    float min_x = 0.0f, min_y = 0.0f, max_x = 0.0f, max_y = 0.0f;
    for (const Subpath& sp : subpaths_) {
        for (const PathPt& p : sp.pts) {
            if (!have) {
                min_x = max_x = p.x;
                min_y = max_y = p.y;
                have = true;
            } else {
                min_x = std::min(min_x, p.x);
                max_x = std::max(max_x, p.x);
                min_y = std::min(min_y, p.y);
                max_y = std::max(max_y, p.y);
            }
        }
    }
    if (!have) return;
    rhi::RectF nr{min_x, min_y, std::max(0.0f, max_x - min_x), std::max(0.0f, max_y - min_y)};
    if (state_.clip_enabled) {
        const float ix0 = std::max(state_.clip_rect.x, nr.x);
        const float iy0 = std::max(state_.clip_rect.y, nr.y);
        const float ix1 = std::min(state_.clip_rect.x + state_.clip_rect.w, nr.x + nr.w);
        const float iy1 = std::min(state_.clip_rect.y + state_.clip_rect.h, nr.y + nr.h);
        nr = rhi::RectF{ix0, iy0, std::max(0.0f, ix1 - ix0), std::max(0.0f, iy1 - iy0)};
    }
    state_.clip_rect = nr;
    state_.clip_enabled = true;
}

void MvCanvas2D::fill() {
    if (subpaths_.empty()) return;
    int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
    compute_clipped_bounds(cx0, cy0, cx1, cy1);
    if (cx0 >= cx1 || cy0 >= cy1) return;
    ensure_mutable_rgba();

    // Fast AA analytical fill for Bitmap.drawCircle
    if (pure_circle_.valid) {
        const float cx = pure_circle_.cx;
        const float cy = pure_circle_.cy;
        const float r = pure_circle_.r;
        const int ix0 = std::max(cx0, static_cast<int>(std::floor(cx - r - 1.0f)));
        const int iy0 = std::max(cy0, static_cast<int>(std::floor(cy - r - 1.0f)));
        const int ix1 = std::min(cx1, static_cast<int>(std::ceil(cx + r + 1.0f)));
        const int iy1 = std::min(cy1, static_cast<int>(std::ceil(cy + r + 1.0f)));
        if (ix0 >= ix1 || iy0 >= iy1) return;
        for (int py = iy0; py < iy1; ++py) {
            const float dy = static_cast<float>(py) + 0.5f - cy;
            for (int px = ix0; px < ix1; ++px) {
                const float dx = static_cast<float>(px) + 0.5f - cx;
                const float dist = std::sqrt(dx * dx + dy * dy);
                const float cov = std::clamp(r + 0.5f - dist, 0.0f, 1.0f);
                if (cov <= 0.0f) continue;
                const rhi::Color4 col =
                    eval_paint(state_.fill_style, static_cast<float>(px) + 0.5f - state_.mat[4],
                               static_cast<float>(py) + 0.5f - state_.mat[5]);
                blend_pixel_unchecked(px, py, col.r / 255.0f, col.g / 255.0f, col.b / 255.0f,
                                      (col.a / 255.0f) * cov);
            }
        }
        expand_non_empty_bounds(ix0, iy0, ix1, iy1);
        record_dirty_rect(ix0, iy0, ix1 - ix0, iy1 - iy0);
        return;
    }

    // General nonzero-winding scanline polygon fill over transformed subpaths.
    float min_y = static_cast<float>(cy1);
    float max_y = static_cast<float>(cy0);
    struct Edge {
        float x0, y0, x1, y1;
        int dir;
    };
    std::vector<Edge> edges;
    for (const Subpath& sp : subpaths_) {
        if (sp.pts.size() < 2u) continue;
        const std::size_t n = sp.pts.size();
        for (std::size_t i = 0u; i < n; ++i) {
            const PathPt& a = sp.pts[i];
            const PathPt& b = sp.pts[(i + 1u) % n];
            if (std::fabs(a.y - b.y) < 1e-6f) continue;
            min_y = std::min({min_y, a.y, b.y});
            max_y = std::max({max_y, a.y, b.y});
            if (a.y < b.y) edges.push_back({a.x, a.y, b.x, b.y, 1});
            else edges.push_back({b.x, b.y, a.x, a.y, -1});
        }
    }
    if (edges.empty()) return;

    const int iy0 = std::max(cy0, static_cast<int>(std::floor(min_y)));
    const int iy1 = std::min(cy1, static_cast<int>(std::ceil(max_y)));
    struct Crossing {
        float x;
        int dir;
    };
    std::vector<Crossing> xs;
    xs.reserve(edges.size());
    int drawn_x0 = cx1;
    int drawn_y0 = cy1;
    int drawn_x1 = cx0;
    int drawn_y1 = cy0;
    for (int py = iy0; py < iy1; ++py) {
        const float sy = static_cast<float>(py) + 0.5f;
        xs.clear();
        for (const Edge& e : edges) {
            if (sy >= e.y0 && sy < e.y1) {
                const float t = (sy - e.y0) / (e.y1 - e.y0);
                xs.push_back({e.x0 + (e.x1 - e.x0) * t, e.dir});
            }
        }
        if (xs.size() < 2u) continue;
        std::sort(xs.begin(), xs.end(),
                  [](const Crossing& a, const Crossing& b) { return a.x < b.x; });
        int winding = 0;
        for (std::size_t i = 0u; i + 1u < xs.size(); ++i) {
            winding += xs[i].dir;
            if (winding != 0) {
                const int sx0 = std::max(cx0, static_cast<int>(std::floor(xs[i].x)));
                const int sx1 = std::min(cx1, static_cast<int>(std::ceil(xs[i + 1u].x)));
                if (sx0 < sx1) {
                    drawn_x0 = std::min(drawn_x0, sx0);
                    drawn_x1 = std::max(drawn_x1, sx1);
                    drawn_y0 = std::min(drawn_y0, py);
                    drawn_y1 = std::max(drawn_y1, py + 1);
                }
                for (int px = sx0; px < sx1; ++px) {
                    const rhi::Color4 col =
                        eval_paint(state_.fill_style, static_cast<float>(px) + 0.5f - state_.mat[4],
                                   sy - state_.mat[5]);
                    blend_pixel_unchecked(px, py, col.r / 255.0f, col.g / 255.0f, col.b / 255.0f,
                                          col.a / 255.0f);
                }
            }
        }
    }
    if (drawn_x0 < drawn_x1 && drawn_y0 < drawn_y1) {
        expand_non_empty_bounds(drawn_x0, drawn_y0, drawn_x1, drawn_y1);
        record_dirty_rect(drawn_x0, drawn_y0, drawn_x1 - drawn_x0, drawn_y1 - drawn_y0);
    }
}

void MvCanvas2D::stroke_subpaths(const std::vector<Subpath>& paths) {
    if (paths.empty() || state_.line_width <= 0.0f) return;
    int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
    compute_clipped_bounds(cx0, cy0, cx1, cy1);
    if (cx0 >= cx1 || cy0 >= cy1) return;

    const float scale = std::sqrt(
        0.5f * (state_.mat[0] * state_.mat[0] + state_.mat[1] * state_.mat[1] +
                state_.mat[2] * state_.mat[2] + state_.mat[3] * state_.mat[3]));
    const float half_w = std::max(0.25f, state_.line_width * std::max(scale, 1e-4f) * 0.5f);
    const float pad = half_w + 1.0f;

    // Gather segments & overall clipped bbox.
    struct Seg {
        float x0, y0, x1, y1;
    };
    std::vector<Seg> segs;
    float min_x = static_cast<float>(cx1);
    float min_y = static_cast<float>(cy1);
    float max_x = static_cast<float>(cx0);
    float max_y = static_cast<float>(cy0);

    for (const Subpath& sp : paths) {
        if (sp.pts.size() < 2u) continue;
        const std::size_t count = sp.closed ? sp.pts.size() : (sp.pts.size() - 1u);
        for (std::size_t i = 0u; i < count; ++i) {
            const PathPt& a = sp.pts[i];
            const PathPt& b = sp.pts[(i + 1u) % sp.pts.size()];
            segs.push_back({a.x, a.y, b.x, b.y});
            min_x = std::min({min_x, a.x, b.x});
            min_y = std::min({min_y, a.y, b.y});
            max_x = std::max({max_x, a.x, b.x});
            max_y = std::max({max_y, a.y, b.y});
        }
    }
    if (segs.empty()) return;

    const int bx0 = std::max(cx0, static_cast<int>(std::floor(min_x - pad)));
    const int by0 = std::max(cy0, static_cast<int>(std::floor(min_y - pad)));
    const int bx1 = std::min(cx1, static_cast<int>(std::ceil(max_x + pad)));
    const int by1 = std::min(cy1, static_cast<int>(std::ceil(max_y + pad)));
    if (bx0 >= bx1 || by0 >= by1) return;

    const int bw = bx1 - bx0;
    const int bh = by1 - by0;
    // Heap coverage buffer eliminates double-alpha seams at polyline joints & rectangle corners.
    std::vector<std::uint8_t> cov_buf(static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh),
                                      0u);

    for (const Seg& s : segs) {
        const int sx0 = std::max(bx0, static_cast<int>(std::floor(std::min(s.x0, s.x1) - pad)));
        const int sy0 = std::max(by0, static_cast<int>(std::floor(std::min(s.y0, s.y1) - pad)));
        const int sx1 = std::min(bx1, static_cast<int>(std::ceil(std::max(s.x0, s.x1) + pad)));
        const int sy1 = std::min(by1, static_cast<int>(std::ceil(std::max(s.y0, s.y1) + pad)));
        const float vx = s.x1 - s.x0;
        const float vy = s.y1 - s.y0;
        const float len_sq = vx * vx + vy * vy;

        for (int py = sy0; py < sy1; ++py) {
            const float fy = static_cast<float>(py) + 0.5f;
            std::uint8_t* crow = cov_buf.data() + static_cast<std::size_t>(py - by0) *
                                                      static_cast<std::size_t>(bw);
            for (int px = sx0; px < sx1; ++px) {
                const float fx = static_cast<float>(px) + 0.5f;
                float t = 0.0f;
                if (len_sq > 1e-8f) {
                    t = std::clamp(((fx - s.x0) * vx + (fy - s.y0) * vy) / len_sq, 0.0f, 1.0f);
                }
                const float dx = fx - (s.x0 + vx * t);
                const float dy = fy - (s.y0 + vy * t);
                const float dist = std::sqrt(dx * dx + dy * dy);
                const float cov = std::clamp(half_w + 0.5f - dist, 0.0f, 1.0f);
                if (cov > 0.0f) {
                    const std::uint8_t c8 = clamp_u8_f(cov * 255.0f);
                    std::uint8_t& dst_c = crow[static_cast<std::size_t>(px - bx0)];
                    if (c8 > dst_c) dst_c = c8;
                }
            }
        }
    }

    for (int py = by0; py < by1; ++py) {
        const std::uint8_t* crow = cov_buf.data() + static_cast<std::size_t>(py - by0) *
                                                        static_cast<std::size_t>(bw);
        for (int px = bx0; px < bx1; ++px) {
            const std::uint8_t c8 = crow[static_cast<std::size_t>(px - bx0)];
            if (c8 == 0u) continue;
            const rhi::Color4 col =
                eval_paint(state_.stroke_style, static_cast<float>(px) + 0.5f - state_.mat[4],
                           static_cast<float>(py) + 0.5f - state_.mat[5]);
            blend_pixel_unchecked(px, py, col.r / 255.0f, col.g / 255.0f, col.b / 255.0f,
                                  (col.a / 255.0f) * (static_cast<float>(c8) / 255.0f));
        }
    }
    expand_non_empty_bounds(bx0, by0, bx1, by1);
    record_dirty_rect(bx0, by0, bx1 - bx0, by1 - by0);
}

void MvCanvas2D::stroke() {
    if (subpaths_.empty() || state_.line_width <= 0.0f) return;
    ensure_mutable_rgba();
    stroke_subpaths(subpaths_);
}

void MvCanvas2D::draw_image(const MvCanvas2D& src, float sx, float sy, float sw, float sh,
                            float dx, float dy, float dw, float dh, bool smooth) {
    if (sw <= 0.0f || sh <= 0.0f || dw == 0.0f || dh == 0.0f) return;
    const auto& src_vec = src.pixels();
    if (src.width_ <= 0 || src.height_ <= 0 || src_vec.empty()) return;

    int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
    compute_clipped_bounds(cx0, cy0, cx1, cy1);
    if (cx0 >= cx1 || cy0 >= cy1) return;

    // Self-copy & COW safety: pin shared read-only buffer or copy owned buffer BEFORE detaching dst.
    std::shared_ptr<const vfs::RgbaImage> self_pin;
    std::vector<std::uint8_t> self_copy;
    const std::uint8_t* src_px = src_vec.data();
    const int src_w = src.width_;
    const int src_h = src.height_;
    if (&src == this) {
        if (shared_ro_image_) {
            self_pin = shared_ro_image_;
            src_px = self_pin->rgba.data();
        } else {
            self_copy = rgba_;
            src_px = self_copy.data();
        }
    }
    ensure_mutable_rgba();

    const int s_min_x = std::clamp(static_cast<int>(std::floor(sx)), 0, src_w - 1);
    const int s_min_y = std::clamp(static_cast<int>(std::floor(sy)), 0, src_h - 1);
    const int s_max_x = std::clamp(static_cast<int>(std::ceil(sx + sw)) - 1, s_min_x, src_w - 1);
    const int s_max_y = std::clamp(static_cast<int>(std::ceil(sy + sh)) - 1, s_min_y, src_h - 1);

    auto sample_src = [&](float u, float v, float& r, float& g, float& b, float& a) noexcept {
        if (!smooth) {
            const int ix = std::clamp(static_cast<int>(std::floor(u)), s_min_x, s_max_x);
            const int iy = std::clamp(static_cast<int>(std::floor(v)), s_min_y, s_max_y);
            const std::uint8_t* p = src_px + (static_cast<std::size_t>(iy) *
                                                  static_cast<std::size_t>(src_w) +
                                              static_cast<std::size_t>(ix)) *
                                                 4u;
            r = p[0] / 255.0f;
            g = p[1] / 255.0f;
            b = p[2] / 255.0f;
            a = p[3] / 255.0f;
            return;
        }
        // Premultiplied bilinear interpolation clamped to the source sub-rect (zero atlas bleed).
        const float fx = u - 0.5f;
        const float fy = v - 0.5f;
        const int x0 = std::clamp(static_cast<int>(std::floor(fx)), s_min_x, s_max_x);
        const int y0 = std::clamp(static_cast<int>(std::floor(fy)), s_min_y, s_max_y);
        const int x1 = std::clamp(x0 + 1, s_min_x, s_max_x);
        const int y1 = std::clamp(y0 + 1, s_min_y, s_max_y);
        const float tx = std::clamp(fx - std::floor(fx), 0.0f, 1.0f);
        const float ty = std::clamp(fy - std::floor(fy), 0.0f, 1.0f);
        const float w00 = (1.0f - tx) * (1.0f - ty);
        const float w10 = tx * (1.0f - ty);
        const float w01 = (1.0f - tx) * ty;
        const float w11 = tx * ty;

        auto at = [&](int ix, int iy) noexcept -> const std::uint8_t* {
            return src_px +
                   (static_cast<std::size_t>(iy) * static_cast<std::size_t>(src_w) +
                    static_cast<std::size_t>(ix)) *
                       4u;
        };
        const std::uint8_t* p00 = at(x0, y0);
        const std::uint8_t* p10 = at(x1, y0);
        const std::uint8_t* p01 = at(x0, y1);
        const std::uint8_t* p11 = at(x1, y1);

        const float a00 = p00[3] / 255.0f;
        const float a10 = p10[3] / 255.0f;
        const float a01 = p01[3] / 255.0f;
        const float a11 = p11[3] / 255.0f;
        a = w00 * a00 + w10 * a10 + w01 * a01 + w11 * a11;
        if (a <= 1e-6f) {
            r = g = b = a = 0.0f;
            return;
        }
        const float inv_a = 1.0f / (a * 255.0f);
        r = (w00 * p00[0] * a00 + w10 * p10[0] * a10 + w01 * p01[0] * a01 + w11 * p11[0] * a11) * inv_a;
        g = (w00 * p00[1] * a00 + w10 * p10[1] * a10 + w01 * p01[1] * a01 + w11 * p11[1] * a11) * inv_a;
        b = (w00 * p00[2] * a00 + w10 * p10[2] * a10 + w01 * p01[2] * a01 + w11 * p11[2] * a11) * inv_a;
    };

    if (is_identity_or_translate()) {
        const float tx = state_.mat[4];
        const float ty = state_.mat[5];
        const float rx0 = std::min(dx, dx + dw) + tx;
        const float ry0 = std::min(dy, dy + dh) + ty;
        const float rx1 = std::max(dx, dx + dw) + tx;
        const float ry1 = std::max(dy, dy + dh) + ty;
        const int ix0 = std::max(cx0, static_cast<int>(std::floor(rx0)));
        const int iy0 = std::max(cy0, static_cast<int>(std::floor(ry0)));
        const int ix1 = std::min(cx1, static_cast<int>(std::ceil(rx1)));
        const int iy1 = std::min(cy1, static_cast<int>(std::ceil(ry1)));
        if (ix0 >= ix1 || iy0 >= iy1) return;

        // Exact 1:1 unscaled integer copy fast path for nearest / identity smooth.
        const bool exact_1to1 = (std::fabs(dw - sw) < 1e-4f) && (std::fabs(dh - sh) < 1e-4f) &&
                                (std::fabs(sx - std::round(sx)) < 1e-4f) &&
                                (std::fabs(sy - std::round(sy)) < 1e-4f) &&
                                (std::fabs(dx + tx - std::round(dx + tx)) < 1e-4f) &&
                                (std::fabs(dy + ty - std::round(dy + ty)) < 1e-4f);
        if (exact_1to1) {
            const int off_x = static_cast<int>(std::lround(sx - (dx + tx)));
            const int off_y = static_cast<int>(std::lround(sy - (dy + ty)));
            const bool fast_src_over =
                (state_.composite == CompositeOp::SourceOver && state_.global_alpha >= 0.9999f);
            for (int py = iy0; py < iy1; ++py) {
                const int src_y = std::clamp(py + off_y, s_min_y, s_max_y);
                const std::uint8_t* src_row =
                    src_px + static_cast<std::size_t>(src_y) * static_cast<std::size_t>(src_w) * 4u;
                std::uint8_t* dst_row =
                    rgba_.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(width_) * 4u;
                for (int px = ix0; px < ix1; ++px) {
                    const int src_x = std::clamp(px + off_x, s_min_x, s_max_x);
                    const std::uint8_t* p = src_row + static_cast<std::size_t>(src_x) * 4u;
                    if (fast_src_over) {
                        const std::uint8_t sa = p[3];
                        if (sa == 0u) continue;
                        blend_src_over_u8(dst_row + static_cast<std::size_t>(px) * 4u, p[0], p[1],
                                          p[2], sa);
                        continue;
                    }
                    blend_pixel_unchecked(px, py, p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f,
                                          p[3] / 255.0f);
                }
            }
            expand_non_empty_bounds(ix0, iy0, ix1, iy1);
            record_dirty_rect(ix0, iy0, ix1 - ix0, iy1 - iy0);
            return;
        }

        const float scale_u = sw / dw;
        const float scale_v = sh / dh;
        const bool fast_src_over =
            (state_.composite == CompositeOp::SourceOver && state_.global_alpha >= 0.9999f);
        if (!smooth && fast_src_over) {
            for (int py = iy0; py < iy1; ++py) {
                const float ly = static_cast<float>(py) + 0.5f - ty;
                const float sv = sy + (ly - dy) * scale_v;
                const int src_y = std::clamp(static_cast<int>(std::floor(sv)), s_min_y, s_max_y);
                const std::uint8_t* srow =
                    src_px + static_cast<std::size_t>(src_y) * static_cast<std::size_t>(src_w) * 4u;
                std::uint8_t* drow =
                    rgba_.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(width_) * 4u;
                for (int px = ix0; px < ix1; ++px) {
                    const float lx = static_cast<float>(px) + 0.5f - tx;
                    const float su = sx + (lx - dx) * scale_u;
                    const int src_x = std::clamp(static_cast<int>(std::floor(su)), s_min_x, s_max_x);
                    const std::uint8_t* p = srow + static_cast<std::size_t>(src_x) * 4u;
                    if (p[3] == 0u) continue;
                    blend_src_over_u8(drow + static_cast<std::size_t>(px) * 4u, p[0], p[1], p[2],
                                      p[3]);
                }
            }
            expand_non_empty_bounds(ix0, iy0, ix1, iy1);
            record_dirty_rect(ix0, iy0, ix1 - ix0, iy1 - iy0);
            return;
        }
        if (smooth && fast_src_over) {
            for (int py = iy0; py < iy1; ++py) {
                const float ly = static_cast<float>(py) + 0.5f - ty;
                const float fy = sy + (ly - dy) * scale_v - 0.5f;
                const int fy_fl = static_cast<int>(std::floor(fy));
                const int y0 = std::clamp(fy_fl, s_min_y, s_max_y);
                const int y1 = std::clamp(fy_fl + 1, s_min_y, s_max_y);
                const std::uint32_t wy = static_cast<std::uint32_t>(
                    std::clamp<int>(static_cast<int>(std::lround((fy - static_cast<float>(fy_fl)) * 256.0f)), 0, 256));
                const std::uint32_t iwy = 256u - wy;
                const std::uint8_t* srow0 =
                    src_px + static_cast<std::size_t>(y0) * static_cast<std::size_t>(src_w) * 4u;
                const std::uint8_t* srow1 =
                    src_px + static_cast<std::size_t>(y1) * static_cast<std::size_t>(src_w) * 4u;
                std::uint8_t* drow =
                    rgba_.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(width_) * 4u;
                for (int px = ix0; px < ix1; ++px) {
                    const float lx = static_cast<float>(px) + 0.5f - tx;
                    const float fx = sx + (lx - dx) * scale_u - 0.5f;
                    const int fx_fl = static_cast<int>(std::floor(fx));
                    const int x0 = std::clamp(fx_fl, s_min_x, s_max_x);
                    const int x1 = std::clamp(fx_fl + 1, s_min_x, s_max_x);
                    const std::uint8_t* p00 = srow0 + static_cast<std::size_t>(x0) * 4u;
                    const std::uint8_t* p10 = srow0 + static_cast<std::size_t>(x1) * 4u;
                    const std::uint8_t* p01 = srow1 + static_cast<std::size_t>(x0) * 4u;
                    const std::uint8_t* p11 = srow1 + static_cast<std::size_t>(x1) * 4u;
                    if ((p00[3] | p10[3] | p01[3] | p11[3]) == 0u) continue;
                    const std::uint32_t wx = static_cast<std::uint32_t>(
                        std::clamp<int>(static_cast<int>(std::lround((fx - static_cast<float>(fx_fl)) * 256.0f)), 0, 256));
                    const std::uint32_t iwx = 256u - wx;
                    const std::uint32_t w00 = iwx * iwy;
                    const std::uint32_t w10 = wx * iwy;
                    const std::uint32_t w01 = iwx * wy;
                    const std::uint32_t w11 = wx * wy;
                    std::uint8_t* d = drow + static_cast<std::size_t>(px) * 4u;
                    if ((p00[3] & p10[3] & p01[3] & p11[3]) == 255u) {
                        const std::uint8_t sr = static_cast<std::uint8_t>(
                            (w00 * p00[0] + w10 * p10[0] + w01 * p01[0] + w11 * p11[0] + 32768u) >> 16);
                        const std::uint8_t sg = static_cast<std::uint8_t>(
                            (w00 * p00[1] + w10 * p10[1] + w01 * p01[1] + w11 * p11[1] + 32768u) >> 16);
                        const std::uint8_t sb = static_cast<std::uint8_t>(
                            (w00 * p00[2] + w10 * p10[2] + w01 * p01[2] + w11 * p11[2] + 32768u) >> 16);
                        d[0] = sr;
                        d[1] = sg;
                        d[2] = sb;
                        d[3] = 255u;
                    } else {
                        const std::uint32_t aw00 = w00 * p00[3];
                        const std::uint32_t aw10 = w10 * p10[3];
                        const std::uint32_t aw01 = w01 * p01[3];
                        const std::uint32_t aw11 = w11 * p11[3];
                        const std::uint32_t a_sum = aw00 + aw10 + aw01 + aw11;
                        if (a_sum == 0u) continue;
                        const std::uint8_t sa = static_cast<std::uint8_t>((a_sum + 32768u) >> 16);
                        if (sa == 0u) continue;
                        const std::uint32_t half = a_sum >> 1;
                        const std::uint8_t sr = static_cast<std::uint8_t>(
                            (aw00 * p00[0] + aw10 * p10[0] + aw01 * p01[0] + aw11 * p11[0] + half) / a_sum);
                        const std::uint8_t sg = static_cast<std::uint8_t>(
                            (aw00 * p00[1] + aw10 * p10[1] + aw01 * p01[1] + aw11 * p11[1] + half) / a_sum);
                        const std::uint8_t sb = static_cast<std::uint8_t>(
                            (aw00 * p00[2] + aw10 * p10[2] + aw01 * p01[2] + aw11 * p11[2] + half) / a_sum);
                        blend_src_over_u8(d, sr, sg, sb, sa);
                    }
                }
            }
            expand_non_empty_bounds(ix0, iy0, ix1, iy1);
            record_dirty_rect(ix0, iy0, ix1 - ix0, iy1 - iy0);
            return;
        }
        for (int py = iy0; py < iy1; ++py) {
            const float ly = static_cast<float>(py) + 0.5f - ty;
            const float sv = sy + (ly - dy) * scale_v;
            for (int px = ix0; px < ix1; ++px) {
                const float lx = static_cast<float>(px) + 0.5f - tx;
                const float su = sx + (lx - dx) * scale_u;
                float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
                sample_src(su, sv, r, g, b, a);
                blend_pixel_unchecked(px, py, r, g, b, a);
            }
        }
        expand_non_empty_bounds(ix0, iy0, ix1, iy1);
        record_dirty_rect(ix0, iy0, ix1 - ix0, iy1 - iy0);
        return;
    }

    // General transformed drawImage
    const float det = state_.mat[0] * state_.mat[3] - state_.mat[1] * state_.mat[2];
    if (std::fabs(det) < 1e-8f) return;
    const float inv_det = 1.0f / det;
    float xs[4], ys[4];
    transform_pt(dx, dy, xs[0], ys[0]);
    transform_pt(dx + dw, dy, xs[1], ys[1]);
    transform_pt(dx + dw, dy + dh, xs[2], ys[2]);
    transform_pt(dx, dy + dh, xs[3], ys[3]);
    const int ix0 = std::max(cx0, static_cast<int>(std::floor(std::min({xs[0], xs[1], xs[2], xs[3]}))));
    const int iy0 = std::max(cy0, static_cast<int>(std::floor(std::min({ys[0], ys[1], ys[2], ys[3]}))));
    const int ix1 = std::min(cx1, static_cast<int>(std::ceil(std::max({xs[0], xs[1], xs[2], xs[3]}))));
    const int iy1 = std::min(cy1, static_cast<int>(std::ceil(std::max({ys[0], ys[1], ys[2], ys[3]}))));
    if (ix0 >= ix1 || iy0 >= iy1) return;

    const float rx0 = std::min(dx, dx + dw);
    const float rx1 = std::max(dx, dx + dw);
    const float ry0 = std::min(dy, dy + dh);
    const float ry1 = std::max(dy, dy + dh);
    for (int py = iy0; py < iy1; ++py) {
        const float pdy = static_cast<float>(py) + 0.5f - state_.mat[5];
        for (int px = ix0; px < ix1; ++px) {
            const float pdx = static_cast<float>(px) + 0.5f - state_.mat[4];
            const float lx = (state_.mat[3] * pdx - state_.mat[2] * pdy) * inv_det;
            const float ly = (-state_.mat[1] * pdx + state_.mat[0] * pdy) * inv_det;
            if (lx >= rx0 && lx <= rx1 && ly >= ry0 && ly <= ry1) {
                const float su = sx + ((lx - dx) / dw) * sw;
                const float sv = sy + ((ly - dy) / dh) * sh;
                float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
                sample_src(su, sv, r, g, b, a);
                blend_pixel_unchecked(px, py, r, g, b, a);
            }
        }
    }
    expand_non_empty_bounds(ix0, iy0, ix1, iy1);
    record_dirty_rect(ix0, iy0, ix1 - ix0, iy1 - iy0);
}

float MvCanvas2D::measure_text_width(std::string_view utf8) const {
    if (utf8.empty()) return 0.0f;
    if (!fonts_) {
        const float px = static_cast<float>(std::clamp(state_.font_px, 6, 256));
        float w = 0.0f;
        std::size_t i = 0u;
        while (i < utf8.size()) {
            const std::uint32_t cp = next_utf8_cp(utf8, i);
            if (cp == '\n' || cp == '\r') continue;
            w += (cp < 0x80u) ? (px * 0.56f) : px;
        }
        return w;
    }
    return fonts_->measure_text_width(state_.font_family, utf8, state_.font_px, state_.font_bold,
                                      state_.font_italic);
}

void MvCanvas2D::render_text_internal(std::string_view utf8, float x, float y, float max_width,
                                      bool is_stroke) {
    if (utf8.empty() || !fonts_ || !fonts_->is_initialized()) return;
    if (is_stroke && state_.line_width <= 0.0f) return;

    int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
    compute_clipped_bounds(cx0, cy0, cx1, cy1);
    if (cx0 >= cx1 || cy0 >= cy1) return;

    const float radius = is_stroke ? std::clamp(state_.line_width * 0.5f, 0.5f, 16.0f) : 0.0f;
    MvFontRegistry::BatchGuard glyph_guard(fonts_);

    // 1. Collect zero-copy glyph pointers and compute total unscaled advance + ascender.
    //    PUA NintendoExt icons (U+E000..U+E1FF) do not shadow regular font ascender.
    struct PlacedGlyph {
        const MvFontRegistry::RasterGlyph* glyph = nullptr;
        std::uint32_t cp = 0u;
        float pen_x = 0.0f;
    };
    std::vector<PlacedGlyph> glyphs;
    glyphs.reserve(std::min<std::size_t>(utf8.size(), 64u));
    float total_w = 0.0f;
    float ascender = static_cast<float>(state_.font_px) * 0.8f;
    bool have_asc = false;
    bool have_non_pua_asc = false;

    std::size_t idx = 0u;
    while (idx < utf8.size()) {
        const std::uint32_t cp = next_utf8_cp(utf8, idx);
        if (cp == '\n' || cp == '\r') continue;
        const MvFontRegistry::RasterGlyph* rg = fonts_->get_cached_glyph(
            state_.font_family, cp, state_.font_px, state_.font_bold, state_.font_italic);
        if (!rg) continue;
        if (rg->ascender > 0.0f) {
            const bool is_pua = (cp >= 0xE000u && cp <= 0xE1FFu);
            if (!is_pua) {
                if (!have_non_pua_asc) {
                    ascender = rg->ascender;
                    have_non_pua_asc = true;
                    have_asc = true;
                }
            } else if (!have_asc) {
                ascender = rg->ascender;
                have_asc = true;
            }
        }
        glyphs.push_back(PlacedGlyph{rg, cp, total_w});
        total_w += rg->advance;
    }
    if (glyphs.empty()) return;

    // 2. Apply maxWidth squeeze, textAlign, textBaseline, and current transform translation.
    const float scale_x =
        (max_width > 0.0f && total_w > max_width && total_w > 1e-4f) ? (max_width / total_w) : 1.0f;
    const bool unscaled = (std::fabs(scale_x - 1.0f) < 1e-4f);
    const float draw_w = total_w * scale_x;

    float origin_x = x;
    if (state_.text_align == TextAlign::Center) origin_x -= draw_w * 0.5f;
    else if (state_.text_align == TextAlign::Right) origin_x -= draw_w;

    float baseline_y = y;
    switch (state_.text_baseline) {
    case TextBaseline::Alphabetic:
        break;
    case TextBaseline::Top:
        baseline_y += ascender;
        break;
    case TextBaseline::Middle:
        baseline_y += ascender * 0.35f;
        break;
    case TextBaseline::Bottom:
        baseline_y -= std::max(0.0f, static_cast<float>(state_.font_px) - ascender);
        break;
    }

    float tx = 0.0f, ty = 0.0f;
    transform_pt(origin_x, baseline_y, tx, ty);
    const int base_y_i = static_cast<int>(std::lround(ty));

    const CanvasPaintStyle& paint = is_stroke ? state_.stroke_style : state_.fill_style;
    const bool fast_solid_over =
        (!paint.is_gradient && state_.composite == CompositeOp::SourceOver);
    const std::uint8_t solid_r = paint.color.r;
    const std::uint8_t solid_g = paint.color.g;
    const std::uint8_t solid_b = paint.color.b;
    const std::uint8_t solid_a =
        clamp_u8_f(static_cast<float>(paint.color.a) * std::clamp(state_.global_alpha, 0.0f, 1.0f));
    if (fast_solid_over && solid_a == 0u) return;

    // For unscaled stroked text, swap glyph pointers to cached pre-dilated stroke masks!
    // Morphological max-dilation distributes identically over pixelwise max: dilate(max(A,B)) == max(dilate(A),dilate(B)).
    if (is_stroke && unscaled) {
        for (PlacedGlyph& pg : glyphs) {
            const MvFontRegistry::RasterGlyph* sg = fonts_->get_cached_stroked_glyph(
                state_.font_family, pg.cp, state_.font_px, state_.font_bold, state_.font_italic,
                radius);
            if (sg) pg.glyph = sg;
        }
    }

    // Fast Path: Single-glyph unscaled text (100% of Window_Message character-by-character typing)
    // composites directly from cached R8 mask with ZERO mask/dilation heap allocation!
    if (glyphs.size() == 1u && unscaled) {
        const MvFontRegistry::RasterGlyph* g = glyphs[0].glyph;
        if (!g || g->width <= 0 || g->height <= 0 || g->alpha.empty()) return;
        const int gx0 = static_cast<int>(std::lround(tx + static_cast<float>(g->bearing_x)));
        const int gy0 = base_y_i - g->bearing_y;
        const int draw_x0 = std::max(cx0, gx0);
        const int draw_y0 = std::max(cy0, gy0);
        const int draw_x1 = std::min(cx1, gx0 + g->width);
        const int draw_y1 = std::min(cy1, gy0 + g->height);
        if (draw_x0 >= draw_x1 || draw_y0 >= draw_y1) return;

        ensure_mutable_rgba();
        const int gw = g->width;
        const std::uint8_t* galpha = g->alpha.data();
        if (fast_solid_over) {
            for (int py = draw_y0; py < draw_y1; ++py) {
                const std::uint8_t* mrow =
                    galpha + static_cast<std::size_t>(py - gy0) * static_cast<std::size_t>(gw);
                std::uint8_t* drow =
                    rgba_.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(width_) * 4u;
                for (int px = draw_x0; px < draw_x1; ++px) {
                    const std::uint8_t cov = mrow[static_cast<std::size_t>(px - gx0)];
                    if (cov == 0u) continue;
                    const std::uint8_t sa =
                        (solid_a == 255u)
                            ? cov
                            : static_cast<std::uint8_t>((static_cast<unsigned>(solid_a) * cov + 127u) / 255u);
                    blend_src_over_u8(drow + static_cast<std::size_t>(px) * 4u, solid_r, solid_g,
                                      solid_b, sa);
                }
            }
        } else {
            for (int py = draw_y0; py < draw_y1; ++py) {
                const std::uint8_t* mrow =
                    galpha + static_cast<std::size_t>(py - gy0) * static_cast<std::size_t>(gw);
                for (int px = draw_x0; px < draw_x1; ++px) {
                    const std::uint8_t cov = mrow[static_cast<std::size_t>(px - gx0)];
                    if (cov == 0u) continue;
                    const rhi::Color4 col =
                        eval_paint(paint, static_cast<float>(px) + 0.5f - state_.mat[4],
                                   static_cast<float>(py) + 0.5f - state_.mat[5]);
                    blend_pixel_unchecked(px, py, col.r / 255.0f, col.g / 255.0f, col.b / 255.0f,
                                          (col.a / 255.0f) * (static_cast<float>(cov) / 255.0f));
                }
            }
        }
        expand_non_empty_bounds(draw_x0, draw_y0, draw_x1, draw_y1);
        record_dirty_rect(draw_x0, draw_y0, draw_x1 - draw_x0, draw_y1 - draw_y0);
        return;
    }

    // 3. Compute tight integer bounding box of all glyphs (+ outline pad only when squeezed stroke).
    const bool need_runtime_dilate = (is_stroke && !unscaled);
    const int pad = need_runtime_dilate ? (static_cast<int>(std::ceil(radius)) + 1) : 0;

    int min_x = width_;
    int min_y = height_;
    int max_x = 0;
    int max_y = 0;
    bool any_ink = false;
    for (const PlacedGlyph& pg : glyphs) {
        const auto* g = pg.glyph;
        if (!g || g->width <= 0 || g->height <= 0 || g->alpha.empty()) continue;
        const float gx0 = tx + (pg.pen_x + static_cast<float>(g->bearing_x)) * scale_x;
        const float gx1 = gx0 + static_cast<float>(g->width) * scale_x;
        const int gy0 = base_y_i - g->bearing_y;
        const int gy1 = gy0 + g->height;
        min_x = std::min(min_x, static_cast<int>(std::floor(gx0)) - pad);
        min_y = std::min(min_y, gy0 - pad);
        max_x = std::max(max_x, static_cast<int>(std::ceil(gx1)) + pad);
        max_y = std::max(max_y, gy1 + pad);
        any_ink = true;
    }
    if (!any_ink) return;

    const int bx0 = std::max(cx0 - pad, min_x);
    const int by0 = std::max(cy0 - pad, min_y);
    const int bx1 = std::min(cx1 + pad, max_x);
    const int by1 = std::min(cy1 + pad, max_y);
    if (bx0 >= bx1 || by0 >= by1) return;

    ensure_mutable_rgba();
    const int bw = bx1 - bx0;
    const int bh = by1 - by0;
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh), 0u);

    // 4. Rasterize combined R8 glyph coverage (prevents overlap double-alpha across adjacent chars).
    for (const PlacedGlyph& pg : glyphs) {
        const auto& g = *pg.glyph;
        if (g.width <= 0 || g.height <= 0 || g.alpha.empty()) continue;
        const float gx0 = tx + (pg.pen_x + static_cast<float>(g.bearing_x)) * scale_x;
        const int gy0 = base_y_i - g.bearing_y;

        if (unscaled) {
            const int ix0 = static_cast<int>(std::lround(gx0));
            const int r0 = std::max(0, by0 - gy0);
            const int r1 = std::min(g.height, by1 - gy0);
            const int c0 = std::max(0, bx0 - ix0);
            const int c1 = std::min(g.width, bx1 - ix0);
            for (int r = r0; r < r1; ++r) {
                const std::uint8_t* srow =
                    g.alpha.data() + static_cast<std::size_t>(r) * static_cast<std::size_t>(g.width);
                std::uint8_t* drow =
                    mask.data() + static_cast<std::size_t>(gy0 + r - by0) * static_cast<std::size_t>(bw);
                for (int c = c0; c < c1; ++c) {
                    const std::uint8_t a = srow[static_cast<std::size_t>(c)];
                    std::uint8_t& d = drow[static_cast<std::size_t>(ix0 + c - bx0)];
                    if (a > d) d = a;
                }
            }
        } else {
            const int dx0 = std::max(bx0, static_cast<int>(std::floor(gx0)));
            const int dx1 = std::min(
                bx1, static_cast<int>(std::ceil(gx0 + static_cast<float>(g.width) * scale_x)));
            for (int r = 0; r < g.height; ++r) {
                const int py = gy0 + r;
                if (py < by0 || py >= by1) continue;
                const std::uint8_t* srow =
                    g.alpha.data() + static_cast<std::size_t>(r) * static_cast<std::size_t>(g.width);
                std::uint8_t* drow =
                    mask.data() + static_cast<std::size_t>(py - by0) * static_cast<std::size_t>(bw);
                for (int px = dx0; px < dx1; ++px) {
                    const float su = (static_cast<float>(px) + 0.5f - gx0) / scale_x - 0.5f;
                    const int sx0 = std::clamp(static_cast<int>(std::floor(su)), 0, g.width - 1);
                    const int sx1 = std::clamp(sx0 + 1, 0, g.width - 1);
                    const float frac = std::clamp(su - std::floor(su), 0.0f, 1.0f);
                    const float cov = static_cast<float>(srow[static_cast<std::size_t>(sx0)]) *
                                          (1.0f - frac) +
                                      static_cast<float>(srow[static_cast<std::size_t>(sx1)]) * frac;
                    const std::uint8_t a = clamp_u8_f(cov);
                    if (a > drow[static_cast<std::size_t>(px - bx0)]) {
                        drow[static_cast<std::size_t>(px - bx0)] = a;
                    }
                }
            }
        }
    }

    // 5. Integer morphological dilation only for horizontally squeezed (scale_x != 1) strokeText.
    std::vector<std::uint8_t> dilated;
    const std::uint8_t* final_mask = mask.data();
    if (need_runtime_dilate) {
        dilated.assign(mask.size(), 0u);
        const std::vector<StrokeTapU8> taps = build_stroke_taps(quantize_stroke_radius(radius));
        for (int y0 = 0; y0 < bh; ++y0) {
            const std::uint8_t* srow =
                mask.data() + static_cast<std::size_t>(y0) * static_cast<std::size_t>(bw);
            for (int x0 = 0; x0 < bw; ++x0) {
                const unsigned v = srow[static_cast<std::size_t>(x0)];
                if (v == 0u) continue;
                for (const StrokeTapU8& t : taps) {
                    const int nx = x0 + t.dx;
                    const int ny = y0 + t.dy;
                    if (nx < 0 || nx >= bw || ny < 0 || ny >= bh) continue;
                    const std::uint8_t c =
                        (t.w == 255u) ? static_cast<std::uint8_t>(v)
                                      : static_cast<std::uint8_t>((v * t.w + 127u) / 255u);
                    std::uint8_t& dst_c =
                        dilated[static_cast<std::size_t>(ny) * static_cast<std::size_t>(bw) +
                                static_cast<std::size_t>(nx)];
                    if (c > dst_c) dst_c = c;
                }
            }
        }
        final_mask = dilated.data();
    }

    // 6. Composite mask once onto destination canvas inside clipped bounds.
    const int draw_y0 = std::max(cy0, by0);
    const int draw_y1 = std::min(cy1, by1);
    const int draw_x0 = std::max(cx0, bx0);
    const int draw_x1 = std::min(cx1, bx1);
    if (fast_solid_over) {
        for (int py = draw_y0; py < draw_y1; ++py) {
            const std::uint8_t* mrow =
                final_mask + static_cast<std::size_t>(py - by0) * static_cast<std::size_t>(bw);
            std::uint8_t* drow =
                rgba_.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(width_) * 4u;
            for (int px = draw_x0; px < draw_x1; ++px) {
                const std::uint8_t cov = mrow[static_cast<std::size_t>(px - bx0)];
                if (cov == 0u) continue;
                const std::uint8_t sa =
                    (solid_a == 255u)
                        ? cov
                        : static_cast<std::uint8_t>((static_cast<unsigned>(solid_a) * cov + 127u) / 255u);
                blend_src_over_u8(drow + static_cast<std::size_t>(px) * 4u, solid_r, solid_g,
                                  solid_b, sa);
            }
        }
    } else {
        for (int py = draw_y0; py < draw_y1; ++py) {
            const std::uint8_t* mrow =
                final_mask + static_cast<std::size_t>(py - by0) * static_cast<std::size_t>(bw);
            for (int px = draw_x0; px < draw_x1; ++px) {
                const std::uint8_t cov = mrow[static_cast<std::size_t>(px - bx0)];
                if (cov == 0u) continue;
                const rhi::Color4 col =
                    eval_paint(paint, static_cast<float>(px) + 0.5f - state_.mat[4],
                               static_cast<float>(py) + 0.5f - state_.mat[5]);
                blend_pixel_unchecked(px, py, col.r / 255.0f, col.g / 255.0f, col.b / 255.0f,
                                      (col.a / 255.0f) * (static_cast<float>(cov) / 255.0f));
            }
        }
    }
    if (draw_x0 < draw_x1 && draw_y0 < draw_y1) {
        expand_non_empty_bounds(draw_x0, draw_y0, draw_x1, draw_y1);
        record_dirty_rect(draw_x0, draw_y0, draw_x1 - draw_x0, draw_y1 - draw_y0);
    }
}

void MvCanvas2D::fill_text(std::string_view utf8, float x, float y, float max_width) {
    render_text_internal(utf8, x, y, max_width, false);
}

void MvCanvas2D::stroke_text(std::string_view utf8, float x, float y, float max_width) {
    render_text_internal(utf8, x, y, max_width, true);
}

std::uint8_t MvCanvas2D::get_alpha_pixel(int x, int y) const noexcept {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return 0u;
    const auto& px = pixels();
    return px[(static_cast<std::size_t>(y) * static_cast<std::size_t>(width_) +
               static_cast<std::size_t>(x)) *
                  4u +
              3u];
}

rhi::Color4 MvCanvas2D::get_pixel(int x, int y) const noexcept {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) {
        return rhi::Color4::rgba(0u, 0u, 0u, 0u);
    }
    const auto& px = pixels();
    const std::uint8_t* p =
        px.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(width_) +
                     static_cast<std::size_t>(x)) *
                        4u;
    return rhi::Color4::rgba(p[0], p[1], p[2], p[3]);
}

void MvCanvas2D::get_image_data(int x, int y, int w, int h,
                                std::vector<std::uint8_t>& out_rgba) const {
    if (w <= 0 || h <= 0) {
        out_rgba.clear();
        return;
    }
    out_rgba.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0u);
    const int sx0 = std::max(0, x);
    const int sy0 = std::max(0, y);
    const int sx1 = std::min(width_, x + w);
    const int sy1 = std::min(height_, y + h);
    if (sx0 >= sx1 || sy0 >= sy1) return;

    const auto& px = pixels();
    const std::size_t copy_bytes = static_cast<std::size_t>(sx1 - sx0) * 4u;
    for (int py = sy0; py < sy1; ++py) {
        const std::uint8_t* src_row =
            px.data() + (static_cast<std::size_t>(py) * static_cast<std::size_t>(width_) +
                         static_cast<std::size_t>(sx0)) *
                            4u;
        std::uint8_t* dst_row =
            out_rgba.data() + (static_cast<std::size_t>(py - y) * static_cast<std::size_t>(w) +
                               static_cast<std::size_t>(sx0 - x)) *
                                  4u;
        std::memcpy(dst_row, src_row, copy_bytes);
    }
}

void MvCanvas2D::put_image_data(int dx, int dy, int w, int h,
                                std::span<const std::uint8_t> rgba) {
    if (w <= 0 || h <= 0) return;
    if (rgba.size() < static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u) return;

    const int tx0 = std::max(0, dx);
    const int ty0 = std::max(0, dy);
    const int tx1 = std::min(width_, dx + w);
    const int ty1 = std::min(height_, dy + h);
    if (tx0 >= tx1 || ty0 >= ty1) return;

    ensure_mutable_rgba();
    const std::size_t copy_bytes = static_cast<std::size_t>(tx1 - tx0) * 4u;
    for (int py = ty0; py < ty1; ++py) {
        const std::uint8_t* src_row =
            rgba.data() + (static_cast<std::size_t>(py - dy) * static_cast<std::size_t>(w) +
                           static_cast<std::size_t>(tx0 - dx)) *
                              4u;
        std::uint8_t* dst_row =
            rgba_.data() + (static_cast<std::size_t>(py) * static_cast<std::size_t>(width_) +
                            static_cast<std::size_t>(tx0)) *
                               4u;
        std::memcpy(dst_row, src_row, copy_bytes);
    }
    expand_non_empty_bounds(tx0, ty0, tx1, ty1);
    record_dirty_rect(tx0, ty0, tx1 - tx0, ty1 - ty0);
}

void MvCanvas2D::adjust_tone(int r, int g, int b) {
    if ((r == 0 && g == 0 && b == 0) || pixels().empty()) return;
    ensure_mutable_rgba();
    for (std::size_t i = 0u; i + 3u < rgba_.size(); i += 4u) {
        rgba_[i + 0u] = clamp_u8_i(static_cast<int>(rgba_[i + 0u]) + r);
        rgba_[i + 1u] = clamp_u8_i(static_cast<int>(rgba_[i + 1u]) + g);
        rgba_[i + 2u] = clamp_u8_i(static_cast<int>(rgba_[i + 2u]) + b);
    }
    record_dirty_full();
}

void MvCanvas2D::rotate_hue(int offset_deg) {
    const int off = ((offset_deg % 360) + 360) % 360;
    if (off == 0 || pixels().empty() || non_empty_bounds_.empty()) return;
    ensure_mutable_rgba();

    static constexpr std::array<float, 256> kInvDelta = []() constexpr {
        std::array<float, 256> lut{};
        lut[0] = 0.0f;
        for (int i = 1; i < 256; ++i) lut[static_cast<std::size_t>(i)] = 1.0f / static_cast<float>(i);
        return lut;
    }();
    const float off6 = static_cast<float>(off) * (1.0f / 60.0f);

    const int x0 = std::clamp(non_empty_bounds_.x, 0, width_);
    const int y0 = std::clamp(non_empty_bounds_.y, 0, height_);
    const int x1 = std::clamp(non_empty_bounds_.x + non_empty_bounds_.w, x0, width_);
    const int y1 = std::clamp(non_empty_bounds_.y + non_empty_bounds_.h, y0, height_);
    if (x0 >= x1 || y0 >= y1) return;

    // Exact RPG Maker MV `Bitmap.prototype.rotateHue` RGB<->HSL transform, simplified algebraically:
    // since c = denom * s = cmax - cmin = delta and m = l - c/2 = cmin, the rotated RGB is a sector
    // permutation of {cmax, cmin, cmin + delta * ((sec & 1) ? (1 - frac) : frac)} with zero fmod/div.
    const std::size_t stride = static_cast<std::size_t>(width_) * 4u;
    std::uint8_t* base = rgba_.data();
    for (int y = y0; y < y1; ++y) {
        std::uint8_t* row = base + static_cast<std::size_t>(y) * stride;
        for (int x = x0; x < x1; ++x) {
            std::uint8_t* px = row + static_cast<std::size_t>(x) * 4u;
            if (px[3] == 0u) continue;
            const int ri = px[0];
            const int gi = px[1];
            const int bi = px[2];
            const int cmin = std::min(ri, std::min(gi, bi));
            const int cmax = std::max(ri, std::max(gi, bi));
            const int delta = cmax - cmin;
            if (delta == 0) continue;

            const float inv = kInvDelta[static_cast<std::size_t>(delta)];
            float h6 = 0.0f;
            if (ri == cmax) {
                h6 = static_cast<float>(gi - bi) * inv;
                if (h6 < 0.0f) h6 += 6.0f;
            } else if (gi == cmax) {
                h6 = static_cast<float>(bi - ri) * inv + 2.0f;
            } else {
                h6 = static_cast<float>(ri - gi) * inv + 4.0f;
            }
            h6 += off6;
            if (h6 >= 6.0f) h6 -= 6.0f;

            const int sec = static_cast<int>(h6);
            const float frac = h6 - static_cast<float>(sec);
            const float t = (sec & 1) ? (1.0f - frac) : frac;
            const std::uint8_t hi = static_cast<std::uint8_t>(cmax);
            const std::uint8_t lo = static_cast<std::uint8_t>(cmin);
            const std::uint8_t mid =
                clamp_u8_f(static_cast<float>(cmin) + static_cast<float>(delta) * t);
            switch (sec) {
                case 0: px[0] = hi;  px[1] = mid; px[2] = lo;  break;
                case 1: px[0] = mid; px[1] = hi;  px[2] = lo;  break;
                case 2: px[0] = lo;  px[1] = hi;  px[2] = mid; break;
                case 3: px[0] = lo;  px[1] = mid; px[2] = hi;  break;
                case 4: px[0] = mid; px[1] = lo;  px[2] = hi;  break;
                default: px[0] = hi; px[1] = lo;  px[2] = mid; break;
            }
        }
    }
    record_dirty_rect(x0, y0, x1 - x0, y1 - y0);
}

void MvCanvas2D::blur() {
    if (width_ <= 0 || height_ <= 0 || pixels().empty()) return;
    ensure_mutable_rgba();
    // Exact RPG Maker MV `Bitmap.prototype.blur`: two separable passes of 3x3 clamped box blur
    // over black, implemented as 1D horizontal [1,1,1] + 1D vertical [1,1,1] integer sums / 9.
    const std::size_t w = static_cast<std::size_t>(width_);
    const std::size_t h = static_cast<std::size_t>(height_);
    std::vector<std::uint8_t> pre(w * h * 3u);
    std::vector<std::uint16_t> hsum(w * h * 3u);

    // Pass 0: premultiply RGB by alpha over black, then separable 3x3 box blur into `pre`.
    for (std::size_t i = 0u; i < w * h; ++i) {
        const std::uint8_t* p = rgba_.data() + i * 4u;
        const unsigned a = p[3];
        if (a == 255u) {
            pre[i * 3u + 0u] = p[0];
            pre[i * 3u + 1u] = p[1];
            pre[i * 3u + 2u] = p[2];
        } else if (a == 0u) {
            pre[i * 3u + 0u] = 0u;
            pre[i * 3u + 1u] = 0u;
            pre[i * 3u + 2u] = 0u;
        } else {
            pre[i * 3u + 0u] = static_cast<std::uint8_t>((p[0] * a + 127u) / 255u);
            pre[i * 3u + 1u] = static_cast<std::uint8_t>((p[1] * a + 127u) / 255u);
            pre[i * 3u + 2u] = static_cast<std::uint8_t>((p[2] * a + 127u) / 255u);
        }
    }

    auto horiz_sum_rgb = [&](const std::vector<std::uint8_t>& src_rgb) noexcept {
        for (std::size_t y = 0u; y < h; ++y) {
            const std::uint8_t* sr = src_rgb.data() + y * w * 3u;
            std::uint16_t* dr = hsum.data() + y * w * 3u;
            if (w == 1u) {
                dr[0] = static_cast<std::uint16_t>(sr[0] * 3u);
                dr[1] = static_cast<std::uint16_t>(sr[1] * 3u);
                dr[2] = static_cast<std::uint16_t>(sr[2] * 3u);
                continue;
            }
            // x = 0 (clamped left = 0)
            dr[0] = static_cast<std::uint16_t>(sr[0] * 2u + sr[3]);
            dr[1] = static_cast<std::uint16_t>(sr[1] * 2u + sr[4]);
            dr[2] = static_cast<std::uint16_t>(sr[2] * 2u + sr[5]);
            for (std::size_t x = 1u; x + 1u < w; ++x) {
                const std::size_t o = x * 3u;
                dr[o + 0u] = static_cast<std::uint16_t>(sr[o - 3u] + sr[o + 0u] + sr[o + 3u]);
                dr[o + 1u] = static_cast<std::uint16_t>(sr[o - 2u] + sr[o + 1u] + sr[o + 4u]);
                dr[o + 2u] = static_cast<std::uint16_t>(sr[o - 1u] + sr[o + 2u] + sr[o + 5u]);
            }
            // x = w - 1 (clamped right = w - 1)
            const std::size_t last = (w - 1u) * 3u;
            dr[last + 0u] = static_cast<std::uint16_t>(sr[last - 3u] + sr[last + 0u] * 2u);
            dr[last + 1u] = static_cast<std::uint16_t>(sr[last - 2u] + sr[last + 1u] * 2u);
            dr[last + 2u] = static_cast<std::uint16_t>(sr[last - 1u] + sr[last + 2u] * 2u);
        }
    };

    // Pass 0 horizontal + vertical -> pre
    horiz_sum_rgb(pre);
    for (std::size_t y = 0u; y < h; ++y) {
        const std::size_t y0 = (y > 0u) ? (y - 1u) : 0u;
        const std::size_t y2 = (y + 1u < h) ? (y + 1u) : (h - 1u);
        const std::uint16_t* r0 = hsum.data() + y0 * w * 3u;
        const std::uint16_t* r1 = hsum.data() + y * w * 3u;
        const std::uint16_t* r2 = hsum.data() + y2 * w * 3u;
        std::uint8_t* dst = pre.data() + y * w * 3u;
        const std::size_t n3 = w * 3u;
        for (std::size_t k = 0u; k < n3; ++k) {
            dst[k] = static_cast<std::uint8_t>((r0[k] + r1[k] + r2[k] + 4u) / 9u);
        }
    }

    // Pass 1 horizontal + vertical -> rgba_ (alpha = 255)
    horiz_sum_rgb(pre);
    for (std::size_t y = 0u; y < h; ++y) {
        const std::size_t y0 = (y > 0u) ? (y - 1u) : 0u;
        const std::size_t y2 = (y + 1u < h) ? (y + 1u) : (h - 1u);
        const std::uint16_t* r0 = hsum.data() + y0 * w * 3u;
        const std::uint16_t* r1 = hsum.data() + y * w * 3u;
        const std::uint16_t* r2 = hsum.data() + y2 * w * 3u;
        std::uint8_t* dst = rgba_.data() + y * w * 4u;
        for (std::size_t x = 0u; x < w; ++x) {
            const std::size_t o3 = x * 3u;
            const std::size_t o4 = x * 4u;
            dst[o4 + 0u] = static_cast<std::uint8_t>((r0[o3 + 0u] + r1[o3 + 0u] + r2[o3 + 0u] + 4u) / 9u);
            dst[o4 + 1u] = static_cast<std::uint8_t>((r0[o3 + 1u] + r1[o3 + 1u] + r2[o3 + 1u] + 4u) / 9u);
            dst[o4 + 2u] = static_cast<std::uint8_t>((r0[o3 + 2u] + r1[o3 + 2u] + r2[o3 + 2u] + 4u) / 9u);
            dst[o4 + 3u] = 255u;
        }
    }
    non_empty_bounds_ = MvDirtyRect{0, 0, width_, height_};
    record_dirty_full();
}

bool MvCanvas2D::to_data_url(std::string_view mime, int jpeg_quality, std::string& out_url,
                             std::string& err) const {
    vfs::RgbaImage img{};
    img.width = width_;
    img.height = height_;
    img.rgba = pixels();
    mime = trim_ascii(mime);
    if (iequals_ascii(mime, "image/jpeg") || iequals_ascii(mime, "image/jpg")) {
        return vfs::encode_jpeg_data_url(img, jpeg_quality, out_url, err);
    }
    return vfs::encode_png_data_url(img, out_url, err);
}

} // namespace winter::mv
