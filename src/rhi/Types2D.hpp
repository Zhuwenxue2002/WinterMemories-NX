#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace winter::rhi {

using TextureHandle = std::uint32_t;

enum class TextureFormat : std::uint8_t {
    RGBA8 = 0,
    R8 = 1,
};

struct RectF {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;

    constexpr bool empty() const noexcept { return w <= 0.0f || h <= 0.0f; }
    constexpr bool contains(float px, float py) const noexcept {
        return px >= x && px <= (x + w) && py >= y && py <= (y + h);
    }
};

struct Color4 {
    std::uint8_t r = 255u;
    std::uint8_t g = 255u;
    std::uint8_t b = 255u;
    std::uint8_t a = 255u;

    static constexpr Color4 rgba(std::uint8_t r, std::uint8_t g, std::uint8_t b,
                                 std::uint8_t a = 255u) noexcept {
        return Color4{r, g, b, a};
    }

    constexpr Color4 with_alpha(float factor) const noexcept {
        const float af = std::clamp(static_cast<float>(a) * factor, 0.0f, 255.0f);
        return Color4{r, g, b, static_cast<std::uint8_t>(af + 0.5f)};
    }

    constexpr std::array<float, 4> to_float4() const noexcept {
        constexpr float kInv = 1.0f / 255.0f;
        return {r * kInv, g * kInv, b * kInv, a * kInv};
    }

    constexpr std::uint32_t pack_abgr() const noexcept {
        return static_cast<std::uint32_t>(r) |
               (static_cast<std::uint32_t>(g) << 8) |
               (static_cast<std::uint32_t>(b) << 16) |
               (static_cast<std::uint32_t>(a) << 24);
    }
};

struct Vertex2D {
    float x = 0.0f;
    float y = 0.0f;
    float u = 0.0f;
    float v = 0.0f;
    std::uint32_t rgba = 0xFFFFFFFFu;
};
static_assert(sizeof(Vertex2D) == 20);

// Per-layer texture sampling filter. Maps 1:1 onto the two Deko3D sampler descriptors
// stored in `samp_mem_`: Slot 0 = Linear (CG / standing art / Picture / text UI),
// Slot 1 = Nearest (tilemap / CharaChip / MapChip / pixel icons).
enum class SamplerFilter : std::uint8_t {
    Linear = 0,
    Nearest = 1,
};

inline constexpr std::uint32_t kSamplerSlotCount = 2u;

constexpr std::uint32_t sampler_slot(SamplerFilter f) noexcept {
    return (f == SamplerFilter::Nearest) ? 1u : 0u;
}

// RPG Maker MV (PIXI v4) sprite shader selection.
enum class MvShaderKind : std::uint8_t {
    Quad = 0, // mv_quad_fsh: Sprite colorTone (RGB add + gray) + blendColor + opacity
    Tone = 1, // mv_tone_fsh: ToneFilter / ColorMatrixFilter 4x5 colour matrix (tone/hue/saturation)
};

// RPG Maker MV blend modes (PIXI.BLEND_MODES NORMAL/ADD/MULTIPLY/SCREEN). Fragment shaders always
// emit premultiplied alpha, so every mode maps onto the exact PIXI v4 WebGL blendFunc pair.
enum class MvBlend : std::uint8_t {
    Normal = 0,   // ONE, ONE_MINUS_SRC_ALPHA
    Add = 1,      // ONE, DST_ALPHA
    Multiply = 2, // DST_COLOR, ONE_MINUS_SRC_ALPHA
    Screen = 3,   // ONE, ONE_MINUS_SRC_COLOR
};

// PIXI ColorMatrixFilter layout: 4 rows (r, g, b, a) x 5 columns (r, g, b, a coefficients + offset).
// Offsets (column 4) are expressed in normalized [0, 1] colour units.
struct ColorMatrix45 {
    float m[20]{1, 0, 0, 0, 0,
                0, 1, 0, 0, 0,
                0, 0, 1, 0, 0,
                0, 0, 0, 1, 0};

    static constexpr ColorMatrix45 identity() noexcept { return ColorMatrix45{}; }

    // Exact PIXI `ColorMatrixFilter._multiply(out, a, b)`: out = a * b (b is applied first, then
    // a). `ToneFilter._loadMatrix(m, true)` therefore equals `multiply(current, m)`.
    static constexpr ColorMatrix45 multiply(const ColorMatrix45& a, const ColorMatrix45& b) noexcept {
        ColorMatrix45 out{};
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 5; ++c) {
                float acc = (c == 4) ? a.m[r * 5 + 4] : 0.0f;
                for (int k = 0; k < 4; ++k) acc += a.m[r * 5 + k] * b.m[k * 5 + c];
                out.m[r * 5 + c] = acc;
            }
        }
        return out;
    }

    // MV `ToneFilter.adjustTone(r, g, b)`: [-255..255] per channel, applied through the alpha column.
    static constexpr ColorMatrix45 tone(float r255, float g255, float b255) noexcept {
        const auto norm = [](float v) noexcept { return std::clamp(v, -255.0f, 255.0f) / 255.0f; };
        ColorMatrix45 t{};
        t.m[3] = norm(r255);
        t.m[8] = norm(g255);
        t.m[13] = norm(b255);
        return t;
    }

    // MV `ToneFilter.adjustSaturation(v)` (PIXI `saturate`): v in [-255..255]; -255 = full gray.
    static constexpr ColorMatrix45 saturation(float v255) noexcept {
        const float amount = std::clamp(v255, -255.0f, 255.0f) / 255.0f;
        const float x = amount * 2.0f / 3.0f + 1.0f;
        const float y = (x - 1.0f) * -0.5f;
        ColorMatrix45 t{};
        t.m[0] = x; t.m[1] = y; t.m[2] = y;
        t.m[5] = y; t.m[6] = x; t.m[7] = y;
        t.m[10] = y; t.m[11] = y; t.m[12] = x;
        return t;
    }

    // MV `ToneFilter.adjustHue(deg)` (PIXI `hue`): rotation in degrees around the luma axis.
    static ColorMatrix45 hue(float degrees) noexcept;
};

struct MvQuadParams {
    MvShaderKind shader = MvShaderKind::Quad;
    MvBlend blend = MvBlend::Normal;
    SamplerFilter filter = SamplerFilter::Linear;
    bool is_solid = false;          // true: skip texture sampling and draw `color` only
    TextureHandle tex = 0u;
    // 4 transformed vertices in current RT logical coordinates: (x0,y0, x1,y1, x2,y2, x3,y3)
    float pos_xy[8]{};
    float uv_xy[8]{};
    float uv_clamp[4]{0.0f, 0.0f, 1.0f, 1.0f}; // min_u, min_v, max_u, max_v
    // Vertex modulate: rgb = tint multiplier, a = opacity.
    Color4 color = Color4::rgba(255, 255, 255, 255);
    // Sprite colorTone: rgb additive offsets in [-1, 1] (= [-255..255] / 255), w = gray [0, 1].
    float tone[4]{0.0f, 0.0f, 0.0f, 0.0f};
    // Sprite blendColor: rgb [0, 1], w = blend amount [0, 1] (= alpha / 255).
    float blend_color[4]{0.0f, 0.0f, 0.0f, 0.0f};
    // MvShaderKind::Tone only: 4x5 colour matrix and PIXI `uAlpha` mix amount.
    ColorMatrix45 color_matrix{};
    float matrix_mix = 1.0f;
    // Optional per-draw scissor rect (MV `WindowLayer._windowMask` / sprite clip) in current RT
    // logical coordinates; converted by compute_scissor_physical() at execution time.
    bool clip_enabled = false;
    RectF clip_rect{};
    // True when sampling an offscreen premultiplied RT (PopLayer composite): fragment shaders
    // unpremultiply `t.rgb / t.a` before tint/tone/matrix so semi-transparent layers never double-darken.
    bool src_premultiplied = false;
};

// Integer pixel rectangle of the letterboxed game canvas inside a physical framebuffer.
struct ViewportRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    constexpr bool empty() const noexcept { return w <= 0 || h <= 0; }
    constexpr bool operator==(const ViewportRect&) const noexcept = default;
};

// Deterministic aspect-preserving centred viewport: the limiting axis fills the framebuffer, the
// other axis is rounded UP to an integer with the same parity as the framebuffer so the black
// bars on both sides are exactly symmetric whole pixels.
//   745x400 -> 1280x720 handheld : {0, 16, 1280, 688}
//   745x400 -> 1920x1080 docked  : {0, 24, 1920, 1032}
constexpr ViewportRect compute_aspect_fit_viewport(int fb_w, int fb_h, float canvas_w,
                                                   float canvas_h) noexcept {
    if (fb_w <= 0 || fb_h <= 0 || !(canvas_w > 0.0f) || !(canvas_h > 0.0f)) return ViewportRect{};
    const auto ceil_same_parity = [](double exact, int full) noexcept -> int {
        int v = static_cast<int>(exact);
        if (static_cast<double>(v) < exact - 1e-4) ++v;
        if (((full - v) & 1) != 0) ++v;
        return std::clamp(v, 1, full);
    };
    const double cw = static_cast<double>(canvas_w);
    const double ch = static_cast<double>(canvas_h);
    const double fw = static_cast<double>(fb_w);
    const double fh = static_cast<double>(fb_h);
    if (fw * ch <= fh * cw) {
        const int h = ceil_same_parity(fw * ch / cw, fb_h);
        return ViewportRect{0, (fb_h - h) / 2, fb_w, h};
    }
    const int w = ceil_same_parity(fh * cw / ch, fb_w);
    return ViewportRect{(fb_w - w) / 2, 0, w, fb_h};
}

// Physical scissor rectangle (render-target pixels) for an MV window mask / sprite clip.
struct ScissorRect {
    std::uint32_t x = 0u;
    std::uint32_t y = 0u;
    std::uint32_t w = 0u;
    std::uint32_t h = 0u;

    constexpr bool operator==(const ScissorRect&) const noexcept = default;
};

// Converts a clip rectangle in current RT logical units into conservative physical pixels
// (floor of the min edge, ceil of the max edge, clamped to the bound RT). Returns false when the
// clipped area is empty so the draw can be skipped.
constexpr bool compute_scissor_physical(RectF clip_logical, float logical_w, float logical_h,
                                        std::uint32_t rt_w, std::uint32_t rt_h,
                                        ScissorRect& out) noexcept {
    if (rt_w == 0u || rt_h == 0u || clip_logical.empty()) return false;
    const auto floor_i = [](double v) noexcept -> double {
        const double t = static_cast<double>(static_cast<long long>(v));
        return (t > v) ? t - 1.0 : t;
    };
    const auto ceil_i = [](double v) noexcept -> double {
        const double t = static_cast<double>(static_cast<long long>(v));
        return (t < v) ? t + 1.0 : t;
    };
    const double kx = static_cast<double>(rt_w) / static_cast<double>(logical_w > 1.0f ? logical_w : 1.0f);
    const double ky = static_cast<double>(rt_h) / static_cast<double>(logical_h > 1.0f ? logical_h : 1.0f);
    const double fw = static_cast<double>(rt_w);
    const double fh = static_cast<double>(rt_h);
    const double x0 = std::clamp(floor_i(static_cast<double>(clip_logical.x) * kx), 0.0, fw);
    const double y0 = std::clamp(floor_i(static_cast<double>(clip_logical.y) * ky), 0.0, fh);
    const double x1 = std::clamp(ceil_i(static_cast<double>(clip_logical.x + clip_logical.w) * kx), x0, fw);
    const double y1 = std::clamp(ceil_i(static_cast<double>(clip_logical.y + clip_logical.h) * ky), y0, fh);
    if (x1 - x0 < 1.0 || y1 - y0 < 1.0) return false;
    out = ScissorRect{static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0),
                      static_cast<std::uint32_t>(x1 - x0), static_cast<std::uint32_t>(y1 - y0)};
    return true;
}

// Maps a physical screen/touch point into logical canvas coordinates. Returns false (and leaves
// outputs untouched) for points on the black letterbox bars so they are safely ignored.
constexpr bool map_screen_to_canvas(const ViewportRect& vp, float canvas_w, float canvas_h,
                                    float sx, float sy, float& out_cx, float& out_cy) noexcept {
    if (vp.empty() || !(canvas_w > 0.0f) || !(canvas_h > 0.0f)) return false;
    const float lx = sx - static_cast<float>(vp.x);
    const float ly = sy - static_cast<float>(vp.y);
    if (lx < 0.0f || ly < 0.0f || lx >= static_cast<float>(vp.w) || ly >= static_cast<float>(vp.h)) {
        return false;
    }
    out_cx = std::clamp(lx * canvas_w / static_cast<float>(vp.w), 0.0f, canvas_w);
    out_cy = std::clamp(ly * canvas_h / static_cast<float>(vp.h), 0.0f, canvas_h);
    return true;
}

// Inverse of map_screen_to_canvas (logical canvas point -> physical screen pixel).
constexpr void map_canvas_to_screen(const ViewportRect& vp, float canvas_w, float canvas_h,
                                    float cx, float cy, float& out_sx, float& out_sy) noexcept {
    const float kx = (canvas_w > 0.0f) ? static_cast<float>(vp.w) / canvas_w : 0.0f;
    const float ky = (canvas_h > 0.0f) ? static_cast<float>(vp.h) / canvas_h : 0.0f;
    out_sx = static_cast<float>(vp.x) + cx * kx;
    out_sy = static_cast<float>(vp.y) + cy * ky;
}

} // namespace winter::rhi
