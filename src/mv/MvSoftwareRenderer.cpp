#include "mv/MvSoftwareRenderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace winter::mv {

namespace {

// Premultiplied RGBA float32 pixel (matches GPU UNORM/FP render target pipeline).
struct PremulPx {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 0.0f;
};

struct LayerBuf {
    int width = 0;
    int height = 0;
    std::vector<PremulPx> px;

    LayerBuf(int w, int h, PremulPx fill)
        : width(w), height(h), px(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), fill) {}
};

inline std::uint8_t float_to_u8(float v) noexcept {
    if (!(v > 0.0f)) return 0u;
    if (v >= 1.0f) return 255u;
    return static_cast<std::uint8_t>(v * 255.0f + 0.5f);
}

inline float fract_pos(float v) noexcept { return v - std::floor(v); }

// Evaluates shaders/mv_quad_fsh.glsl or shaders/mv_tone_fsh.glsl on straight texel (tr,tg,tb,ta)
// and emits premultiplied fragment output (sr, sg, sb, sa).
inline PremulPx shade_fragment(const MvDrawCmd& cmd, float tr, float tg, float tb, float ta,
                               float vr, float vg, float vb, float va) noexcept {
    if (cmd.shader == MvShaderKind::Tone) {
        // Exact shaders/mv_tone_fsh.glsl:
        //   c = t * v_col
        //   r = clamp(M * c + offset, 0, 1)
        //   rgb = mix(c.rgb, r.rgb, clamp(matrix_mix, 0, 1))
        //   o_color = vec4(rgb * r.a, r.a)
        const float cr = tr * vr;
        const float cg = tg * vg;
        const float cb = tb * vb;
        const float ca = ta * va;
        const float* m = cmd.color_matrix.m;
        const float rr = std::clamp(m[0] * cr + m[1] * cg + m[2] * cb + m[3] * ca + m[4], 0.0f, 1.0f);
        const float rg = std::clamp(m[5] * cr + m[6] * cg + m[7] * cb + m[8] * ca + m[9], 0.0f, 1.0f);
        const float rb = std::clamp(m[10] * cr + m[11] * cg + m[12] * cb + m[13] * ca + m[14], 0.0f, 1.0f);
        const float ra = std::clamp(m[15] * cr + m[16] * cg + m[17] * cb + m[18] * ca + m[19], 0.0f, 1.0f);
        const float mix_k = std::clamp(cmd.matrix_mix, 0.0f, 1.0f);
        const float mr = cr + (rr - cr) * mix_k;
        const float mg = cg + (rg - cg) * mix_k;
        const float mb = cb + (rb - cb) * mix_k;
        return PremulPx{mr * ra, mg * ra, mb * ra, ra};
    }

    // Exact shaders/mv_quad_fsh.glsl:
    //   1. gray blend towards luma (0.299, 0.587, 0.114)
    //   2. additive RGB tone [-1, 1] clamped [0, 1]
    //   3. blendColor mix
    //   4. vertex modulate & premultiply
    float r = tr;
    float g = tg;
    float b = tb;
    const float gray = std::clamp(cmd.tone.tone[3], 0.0f, 1.0f);
    if (gray > 0.0f) {
        const float luma = 0.299f * r + 0.587f * g + 0.114f * b;
        r += (luma - r) * gray;
        g += (luma - g) * gray;
        b += (luma - b) * gray;
    }
    const float tr_add = std::clamp(cmd.tone.tone[0], -1.0f, 1.0f);
    const float tg_add = std::clamp(cmd.tone.tone[1], -1.0f, 1.0f);
    const float tb_add = std::clamp(cmd.tone.tone[2], -1.0f, 1.0f);
    if (tr_add != 0.0f || tg_add != 0.0f || tb_add != 0.0f) {
        r = std::clamp(r + tr_add, 0.0f, 1.0f);
        g = std::clamp(g + tg_add, 0.0f, 1.0f);
        b = std::clamp(b + tb_add, 0.0f, 1.0f);
    }
    const float bw = std::clamp(cmd.tone.blend_color[3], 0.0f, 1.0f);
    if (bw > 0.0f) {
        r += (cmd.tone.blend_color[0] - r) * bw;
        g += (cmd.tone.blend_color[1] - g) * bw;
        b += (cmd.tone.blend_color[2] - b) * bw;
    }
    r *= vr;
    g *= vg;
    b *= vb;
    const float a = ta * va;
    return PremulPx{r * a, g * a, b * a, a};
}

// Exact Deko3dBackend / PIXI v4 premultiplied blendFunc equations.
inline void blend_premul(PremulPx& dst, const PremulPx& src, MvBlendMode mode) noexcept {
    switch (mode) {
    case MvBlendMode::Normal: {
        // ONE, ONE_MINUS_SRC_ALPHA
        const float inv_sa = 1.0f - src.a;
        dst.r = std::clamp(src.r + dst.r * inv_sa, 0.0f, 1.0f);
        dst.g = std::clamp(src.g + dst.g * inv_sa, 0.0f, 1.0f);
        dst.b = std::clamp(src.b + dst.b * inv_sa, 0.0f, 1.0f);
        dst.a = std::clamp(src.a + dst.a * inv_sa, 0.0f, 1.0f);
        break;
    }
    case MvBlendMode::Add: {
        // ONE, ONE (premultiplied Porter-Duff `lighter`, matching Deko3dBackend::mv_blend_factors)
        dst.r = std::clamp(src.r + dst.r, 0.0f, 1.0f);
        dst.g = std::clamp(src.g + dst.g, 0.0f, 1.0f);
        dst.b = std::clamp(src.b + dst.b, 0.0f, 1.0f);
        dst.a = std::clamp(src.a + dst.a, 0.0f, 1.0f);
        break;
    }
    case MvBlendMode::Multiply: {
        // RGB: DST_COLOR, ONE_MINUS_SRC_ALPHA; A: DST_ALPHA, ONE_MINUS_SRC_ALPHA
        const float inv_sa = 1.0f - src.a;
        dst.r = std::clamp(src.r * dst.r + dst.r * inv_sa, 0.0f, 1.0f);
        dst.g = std::clamp(src.g * dst.g + dst.g * inv_sa, 0.0f, 1.0f);
        dst.b = std::clamp(src.b * dst.b + dst.b * inv_sa, 0.0f, 1.0f);
        dst.a = std::clamp(src.a * dst.a + dst.a * inv_sa, 0.0f, 1.0f);
        break;
    }
    case MvBlendMode::Screen: {
        // RGB: ONE, ONE_MINUS_SRC_COLOR; A: ONE, ONE_MINUS_SRC_ALPHA
        dst.r = std::clamp(src.r + dst.r * (1.0f - src.r), 0.0f, 1.0f);
        dst.g = std::clamp(src.g + dst.g * (1.0f - src.g), 0.0f, 1.0f);
        dst.b = std::clamp(src.b + dst.b * (1.0f - src.b), 0.0f, 1.0f);
        dst.a = std::clamp(src.a + dst.a * (1.0f - src.a), 0.0f, 1.0f);
        break;
    }
    }
}

inline void sample_surface(const MvSurfaceView& surf, const MvDrawCmd& cmd, float u, float v,
                           float& tr, float& tg, float& tb, float& ta) noexcept {
    if (cmd.uv_repeat) {
        const float span_u = cmd.uv_clamp[2] - cmd.uv_clamp[0];
        const float span_v = cmd.uv_clamp[3] - cmd.uv_clamp[1];
        u = cmd.uv_clamp[0] + fract_pos(u) * (span_u > 0.0f ? span_u : 1.0f);
        v = cmd.uv_clamp[1] + fract_pos(v) * (span_v > 0.0f ? span_v : 1.0f);
    } else {
        u = std::clamp(u, cmd.uv_clamp[0], cmd.uv_clamp[2]);
        v = std::clamp(v, cmd.uv_clamp[1], cmd.uv_clamp[3]);
    }

    const int tw = surf.width;
    const int th = surf.height;
    if (cmd.sampler == MvSamplerMode::Nearest) {
        const int ix = std::clamp(static_cast<int>(std::floor(u * static_cast<float>(tw))), 0, tw - 1);
        const int iy = std::clamp(static_cast<int>(std::floor(v * static_cast<float>(th))), 0, th - 1);
        const std::uint8_t* p =
            surf.rgba + (static_cast<std::size_t>(iy) * static_cast<std::size_t>(tw) +
                         static_cast<std::size_t>(ix)) *
                            4u;
        tr = p[0] / 255.0f;
        tg = p[1] / 255.0f;
        tb = p[2] / 255.0f;
        ta = p[3] / 255.0f;
        return;
    }

    // Hardware-matching straight-RGBA bilinear interpolation (DkFilter_Linear).
    const float fx = u * static_cast<float>(tw) - 0.5f;
    const float fy = v * static_cast<float>(th) - 0.5f;
    const int ix0_raw = static_cast<int>(std::floor(fx));
    const int iy0_raw = static_cast<int>(std::floor(fy));
    int x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    if (cmd.uv_repeat) {
        auto wrap_i = [](int k, int n) noexcept {
            const int r = k % n;
            return (r < 0) ? (r + n) : r;
        };
        x0 = wrap_i(ix0_raw, tw);
        x1 = wrap_i(ix0_raw + 1, tw);
        y0 = wrap_i(iy0_raw, th);
        y1 = wrap_i(iy0_raw + 1, th);
    } else {
        x0 = std::clamp(ix0_raw, 0, tw - 1);
        x1 = std::clamp(ix0_raw + 1, 0, tw - 1);
        y0 = std::clamp(iy0_raw, 0, th - 1);
        y1 = std::clamp(iy0_raw + 1, 0, th - 1);
    }
    const float tx = fx - std::floor(fx);
    const float ty = fy - std::floor(fy);
    const float w00 = (1.0f - tx) * (1.0f - ty);
    const float w10 = tx * (1.0f - ty);
    const float w01 = (1.0f - tx) * ty;
    const float w11 = tx * ty;

    auto at = [&](int ix, int iy) noexcept -> const std::uint8_t* {
        return surf.rgba + (static_cast<std::size_t>(iy) * static_cast<std::size_t>(tw) +
                            static_cast<std::size_t>(ix)) *
                               4u;
    };
    const std::uint8_t* p00 = at(x0, y0);
    const std::uint8_t* p10 = at(x1, y0);
    const std::uint8_t* p01 = at(x0, y1);
    const std::uint8_t* p11 = at(x1, y1);

    constexpr float kInv = 1.0f / 255.0f;
    tr = (w00 * p00[0] + w10 * p10[0] + w01 * p01[0] + w11 * p11[0]) * kInv;
    tg = (w00 * p00[1] + w10 * p10[1] + w01 * p01[1] + w11 * p11[1]) * kInv;
    tb = (w00 * p00[2] + w10 * p10[2] + w01 * p01[2] + w11 * p11[2]) * kInv;
    ta = (w00 * p00[3] + w10 * p10[3] + w01 * p01[3] + w11 * p11[3]) * kInv;
}

void rasterize_triangle(LayerBuf& dst, const MvDrawCmd& cmd, const MvSurfaceView* surf,
                        int clip_x0, int clip_y0, int clip_x1, int clip_y1,
                        int i0, int i1, int i2, float vr, float vg, float vb, float va) noexcept {
    const float x0 = cmd.pos_xy[i0 * 2 + 0];
    const float y0 = cmd.pos_xy[i0 * 2 + 1];
    const float x1 = cmd.pos_xy[i1 * 2 + 0];
    const float y1 = cmd.pos_xy[i1 * 2 + 1];
    const float x2 = cmd.pos_xy[i2 * 2 + 0];
    const float y2 = cmd.pos_xy[i2 * 2 + 1];

    const float u0 = cmd.uv_xy[i0 * 2 + 0];
    const float v0 = cmd.uv_xy[i0 * 2 + 1];
    const float u1 = cmd.uv_xy[i1 * 2 + 0];
    const float v1 = cmd.uv_xy[i1 * 2 + 1];
    const float u2 = cmd.uv_xy[i2 * 2 + 0];
    const float v2 = cmd.uv_xy[i2 * 2 + 1];

    const float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
    if (std::fabs(area) < 1e-6f) return;
    const float inv_area = 1.0f / area;
    const float sign = (area > 0.0f) ? 1.0f : -1.0f;

    const int bx0 = std::max(clip_x0, static_cast<int>(std::floor(std::min({x0, x1, x2}))));
    const int by0 = std::max(clip_y0, static_cast<int>(std::floor(std::min({y0, y1, y2}))));
    const int bx1 = std::min(clip_x1, static_cast<int>(std::ceil(std::max({x0, x1, x2}))));
    const int by1 = std::min(clip_y1, static_cast<int>(std::ceil(std::max({y0, y1, y2}))));
    if (bx0 >= bx1 || by0 >= by1) return;

    // Top-left edge tie-breaker prevents cracks AND double-blending along the shared quad diagonal.
    auto is_top_left = [sign](float ax, float ay, float bx, float by) noexcept {
        const float dy = (by - ay) * sign;
        const float dx = (bx - ax) * sign;
        return (dy < 0.0f) || (dy == 0.0f && dx > 0.0f);
    };
    const bool tl0 = is_top_left(x1, y1, x2, y2);
    const bool tl1 = is_top_left(x2, y2, x0, y0);
    const bool tl2 = is_top_left(x0, y0, x1, y1);

    for (int py = by0; py < by1; ++py) {
        const float fy = static_cast<float>(py) + 0.5f;
        PremulPx* row =
            dst.px.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(dst.width);
        for (int px = bx0; px < bx1; ++px) {
            const float fx = static_cast<float>(px) + 0.5f;
            const float e0 = ((x2 - x1) * (fy - y1) - (y2 - y1) * (fx - x1)) * sign;
            const float e1 = ((x0 - x2) * (fy - y2) - (y0 - y2) * (fx - x2)) * sign;
            const float e2 = ((x1 - x0) * (fy - y0) - (y1 - y0) * (fx - x0)) * sign;
            if ((e0 < 0.0f || (e0 == 0.0f && !tl0)) ||
                (e1 < 0.0f || (e1 == 0.0f && !tl1)) ||
                (e2 < 0.0f || (e2 == 0.0f && !tl2))) {
                continue;
            }
            const float w0 = (e0 * sign) * inv_area;
            const float w1 = (e1 * sign) * inv_area;
            const float w2 = 1.0f - w0 - w1;

            float tr = 1.0f, tg = 1.0f, tb = 1.0f, ta = 1.0f;
            if (surf) {
                const float u = w0 * u0 + w1 * u1 + w2 * u2;
                const float v = w0 * v0 + w1 * v1 + w2 * v2;
                sample_surface(*surf, cmd, u, v, tr, tg, tb, ta);
                if (cmd.shader == MvShaderKind::Quad &&
                    (cmd.blend == MvBlendMode::Normal || cmd.blend == MvBlendMode::Add ||
                     cmd.blend == MvBlendMode::Screen) &&
                    ta <= 0.0f) {
                    continue;
                }
            }
            const PremulPx frag = shade_fragment(cmd, tr, tg, tb, ta, vr, vg, vb, va);
            blend_premul(row[static_cast<std::size_t>(px)], frag, cmd.blend);
        }
    }
}

void draw_quad_cmd(LayerBuf& dst, const MvDrawCmd& cmd,
                   const FlatMap<SurfaceId, MvSurfaceView>& surfaces) noexcept {
    if (cmd.color.a == 0u && cmd.blend != MvBlendMode::Multiply) return;

    int clip_x0 = 0, clip_y0 = 0, clip_x1 = dst.width, clip_y1 = dst.height;
    if (cmd.clip_enabled) {
        rhi::ScissorRect sc{};
        if (!rhi::compute_scissor_physical(cmd.clip_rect, static_cast<float>(dst.width),
                                           static_cast<float>(dst.height),
                                           static_cast<std::uint32_t>(dst.width),
                                           static_cast<std::uint32_t>(dst.height), sc)) {
            return;
        }
        clip_x0 = static_cast<int>(sc.x);
        clip_y0 = static_cast<int>(sc.y);
        clip_x1 = static_cast<int>(sc.x + sc.w);
        clip_y1 = static_cast<int>(sc.y + sc.h);
    }

    const MvSurfaceView* surf = nullptr;
    if (!cmd.is_solid && cmd.surface != 0u) {
        auto it = surfaces.find(cmd.surface);
        if (it == surfaces.end() || !it->second.rgba || it->second.width <= 0 ||
            it->second.height <= 0) {
            return;
        }
        surf = &it->second;
    }

    constexpr float kInv = 1.0f / 255.0f;
    const float vr = cmd.color.r * kInv;
    const float vg = cmd.color.g * kInv;
    const float vb = cmd.color.b * kInv;
    const float va = cmd.color.a * kInv;

    // Fast path for upright axis-aligned quads (TL=0, TR=1, BR=2, BL=3).
    const float x0 = cmd.pos_xy[0], y0 = cmd.pos_xy[1];
    const float x1 = cmd.pos_xy[2], y1 = cmd.pos_xy[3];
    const float x2 = cmd.pos_xy[4], y2 = cmd.pos_xy[5];
    const float x3 = cmd.pos_xy[6], y3 = cmd.pos_xy[7];
    const bool axis_aligned = (std::fabs(y0 - y1) < 1e-4f) && (std::fabs(y2 - y3) < 1e-4f) &&
                              (std::fabs(x0 - x3) < 1e-4f) && (std::fabs(x1 - x2) < 1e-4f) &&
                              (x1 > x0) && (y2 > y0);
    if (axis_aligned) {
        const float u0 = cmd.uv_xy[0], v0 = cmd.uv_xy[1];
        const float u1 = cmd.uv_xy[2], v1 = cmd.uv_xy[5];
        const bool uv_axis = (std::fabs(cmd.uv_xy[1] - cmd.uv_xy[3]) < 1e-5f) &&
                             (std::fabs(cmd.uv_xy[5] - cmd.uv_xy[7]) < 1e-5f) &&
                             (std::fabs(cmd.uv_xy[0] - cmd.uv_xy[6]) < 1e-5f) &&
                             (std::fabs(cmd.uv_xy[2] - cmd.uv_xy[4]) < 1e-5f);
        if (uv_axis) {
            const int bx0 = std::max(clip_x0, static_cast<int>(std::floor(x0)));
            const int by0 = std::max(clip_y0, static_cast<int>(std::floor(y0)));
            const int bx1 = std::min(clip_x1, static_cast<int>(std::ceil(x1)));
            const int by1 = std::min(clip_y1, static_cast<int>(std::ceil(y2)));
            if (bx0 >= bx1 || by0 >= by1) return;

            const int px0 = std::max(bx0, static_cast<int>(std::ceil(x0 - 0.5f)));
            const int py0 = std::max(by0, static_cast<int>(std::ceil(y0 - 0.5f)));
            const int px1 = std::min(bx1, static_cast<int>(std::ceil(x1 - 0.5f)));
            const int py1 = std::min(by1, static_cast<int>(std::ceil(y2 - 0.5f)));
            if (px0 >= px1 || py0 >= py1) return;

            const bool untoned = (cmd.shader == MvShaderKind::Quad && cmd.tone.is_identity());
            const bool normal_blend = (cmd.blend == MvBlendMode::Normal);
            const bool unit_tint = (cmd.color.r == 255u && cmd.color.g == 255u && cmd.color.b == 255u);
            const bool unit_alpha = (cmd.color.a == 255u);

            // Fast Path 1: Solid color quad (pre-shaded once outside loops)
            if (!surf) {
                const PremulPx frag = shade_fragment(cmd, 1.0f, 1.0f, 1.0f, 1.0f, vr, vg, vb, va);
                if (frag.a <= 0.0f && cmd.blend != MvBlendMode::Multiply) return;
                if (normal_blend && frag.a >= 1.0f) {
                    for (int py = py0; py < py1; ++py) {
                        PremulPx* row = dst.px.data() +
                                        static_cast<std::size_t>(py) * static_cast<std::size_t>(dst.width);
                        for (int px = px0; px < px1; ++px) {
                            row[static_cast<std::size_t>(px)] = frag;
                        }
                    }
                } else if (normal_blend) {
                    const float inv_sa = 1.0f - frag.a;
                    for (int py = py0; py < py1; ++py) {
                        PremulPx* row = dst.px.data() +
                                        static_cast<std::size_t>(py) * static_cast<std::size_t>(dst.width);
                        for (int px = px0; px < px1; ++px) {
                            PremulPx& d = row[static_cast<std::size_t>(px)];
                            d.r = frag.r + d.r * inv_sa;
                            d.g = frag.g + d.g * inv_sa;
                            d.b = frag.b + d.b * inv_sa;
                            d.a = frag.a + d.a * inv_sa;
                        }
                    }
                } else {
                    for (int py = py0; py < py1; ++py) {
                        PremulPx* row = dst.px.data() +
                                        static_cast<std::size_t>(py) * static_cast<std::size_t>(dst.width);
                        for (int px = px0; px < px1; ++px) {
                            blend_premul(row[static_cast<std::size_t>(px)], frag, cmd.blend);
                        }
                    }
                }
                return;
            }

            const int tw = surf->width;
            const int th = surf->height;
            const float ftw = static_cast<float>(tw);
            const float fth = static_cast<float>(th);
            const float qw = x1 - x0;
            const float qh = y2 - y0;
            const float inv_w = 1.0f / qw;
            const float inv_h = 1.0f / qh;

            // Fast Path 2: 1:1 unscaled integer-aligned untoned textured quad (Normal blend,
            // both non-repeat and full-texture uv_repeat). Matches Nearest & Linear identically.
            const bool full_repeat =
                cmd.uv_repeat && std::fabs(cmd.uv_clamp[0]) < 1e-5f &&
                std::fabs(cmd.uv_clamp[1]) < 1e-5f && std::fabs(cmd.uv_clamp[2] - 1.0f) < 1e-5f &&
                std::fabs(cmd.uv_clamp[3] - 1.0f) < 1e-5f;
            auto wrap_i = [](int k, int n) noexcept {
                const int r = k % n;
                return (r < 0) ? (r + n) : r;
            };

            if (untoned && normal_blend && (!cmd.uv_repeat || full_repeat)) {
                const float u_span = (u1 - u0) * ftw;
                const float v_span = (v1 - v0) * fth;
                const float off_xf = u0 * ftw - x0;
                const float off_yf = v0 * fth - y0;
                const int off_x = static_cast<int>(std::lround(off_xf));
                const int off_y = static_cast<int>(std::lround(off_yf));
                const bool is_1to1 = (std::fabs(u_span - qw) < 1e-3f) &&
                                     (std::fabs(v_span - qh) < 1e-3f) &&
                                     (std::fabs(off_xf - static_cast<float>(off_x)) < 1e-3f) &&
                                     (std::fabs(off_yf - static_cast<float>(off_y)) < 1e-3f);
                if (is_1to1) {
                    const int min_sx = std::clamp(static_cast<int>(std::floor(cmd.uv_clamp[0] * ftw)), 0, tw - 1);
                    const int max_sx = std::clamp(static_cast<int>(std::floor(cmd.uv_clamp[2] * ftw)), 0, tw - 1);
                    const int min_sy = std::clamp(static_cast<int>(std::floor(cmd.uv_clamp[1] * fth)), 0, th - 1);
                    const int max_sy = std::clamp(static_cast<int>(std::floor(cmd.uv_clamp[3] * fth)), 0, th - 1);
                    const float va_inv = va * kInv;
                    const float vr_inv = vr * kInv;
                    const float vg_inv = vg * kInv;
                    const float vb_inv = vb * kInv;
                    for (int py = py0; py < py1; ++py) {
                        const int sy = cmd.uv_repeat ? wrap_i(py + off_y, th)
                                                     : std::clamp(py + off_y, min_sy, max_sy);
                        const std::uint8_t* srow =
                            surf->rgba + static_cast<std::size_t>(sy) * static_cast<std::size_t>(tw) * 4u;
                        PremulPx* drow =
                            dst.px.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(dst.width);
                        if (unit_tint && unit_alpha) {
                            for (int px = px0; px < px1; ++px) {
                                const int sx = cmd.uv_repeat ? wrap_i(px + off_x, tw)
                                                             : std::clamp(px + off_x, min_sx, max_sx);
                                const std::uint8_t* p = srow + static_cast<std::size_t>(sx) * 4u;
                                const std::uint8_t pa = p[3];
                                if (pa == 0u) continue;
                                PremulPx& d = drow[static_cast<std::size_t>(px)];
                                if (pa == 255u) {
                                    d.r = p[0] * kInv;
                                    d.g = p[1] * kInv;
                                    d.b = p[2] * kInv;
                                    d.a = 1.0f;
                                } else {
                                    const float sa = pa * kInv;
                                    const float k = sa * kInv;
                                    const float inv_sa = 1.0f - sa;
                                    d.r = p[0] * k + d.r * inv_sa;
                                    d.g = p[1] * k + d.g * inv_sa;
                                    d.b = p[2] * k + d.b * inv_sa;
                                    d.a = sa + d.a * inv_sa;
                                }
                            }
                        } else {
                            for (int px = px0; px < px1; ++px) {
                                const int sx = cmd.uv_repeat ? wrap_i(px + off_x, tw)
                                                             : std::clamp(px + off_x, min_sx, max_sx);
                                const std::uint8_t* p = srow + static_cast<std::size_t>(sx) * 4u;
                                const std::uint8_t pa = p[3];
                                if (pa == 0u) continue;
                                const float sa = pa * va_inv;
                                const float inv_sa = 1.0f - sa;
                                PremulPx& d = drow[static_cast<std::size_t>(px)];
                                d.r = (p[0] * vr_inv) * sa + d.r * inv_sa;
                                d.g = (p[1] * vg_inv) * sa + d.g * inv_sa;
                                d.b = (p[2] * vb_inv) * sa + d.b * inv_sa;
                                d.a = sa + d.a * inv_sa;
                            }
                        }
                    }
                    return;
                }
            }

            // Fast Path 3: Scaled / subpixel untoned textured quad (Normal or Add blend,
            // non-repeat or full-texture repeat, row-hoisted with alpha==0 skip).
            if (untoned && (normal_blend || cmd.blend == MvBlendMode::Add) &&
                (!cmd.uv_repeat || full_repeat)) {
                const bool add_blend = (cmd.blend == MvBlendMode::Add);
                const float du = (u1 - u0) * inv_w;
                const float dv = (v1 - v0) * inv_h;
                const float u_start = u0 + (static_cast<float>(px0) + 0.5f - x0) * du;
                const float v_start = v0 + (static_cast<float>(py0) + 0.5f - y0) * dv;
                const float uc0 = cmd.uv_clamp[0];
                const float vc0 = cmd.uv_clamp[1];
                const float uc1 = cmd.uv_clamp[2];
                const float vc1 = cmd.uv_clamp[3];
                const float vr_inv = vr * kInv;
                const float vg_inv = vg * kInv;
                const float vb_inv = vb * kInv;
                const float va_inv = va * kInv;

                if (cmd.sampler == MvSamplerMode::Nearest) {
                    for (int py = py0; py < py1; ++py) {
                        const float v_raw = v_start + static_cast<float>(py - py0) * dv;
                        const float v = cmd.uv_repeat ? fract_pos(v_raw) : std::clamp(v_raw, vc0, vc1);
                        const int iy = std::clamp(static_cast<int>(std::floor(v * fth)), 0, th - 1);
                        const std::uint8_t* srow =
                            surf->rgba + static_cast<std::size_t>(iy) * static_cast<std::size_t>(tw) * 4u;
                        PremulPx* drow =
                            dst.px.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(dst.width);
                        float u_cur = u_start;
                        for (int px = px0; px < px1; ++px, u_cur += du) {
                            const float u = cmd.uv_repeat ? fract_pos(u_cur) : std::clamp(u_cur, uc0, uc1);
                            const int ix = std::clamp(static_cast<int>(std::floor(u * ftw)), 0, tw - 1);
                            const std::uint8_t* p = srow + static_cast<std::size_t>(ix) * 4u;
                            const std::uint8_t pa = p[3];
                            if (pa == 0u) continue;
                            PremulPx& d = drow[static_cast<std::size_t>(px)];
                            if (!add_blend) {
                                if (pa == 255u && unit_tint && unit_alpha) {
                                    d.r = p[0] * kInv;
                                    d.g = p[1] * kInv;
                                    d.b = p[2] * kInv;
                                    d.a = 1.0f;
                                } else {
                                    const float sa = pa * va_inv;
                                    const float inv_sa = 1.0f - sa;
                                    d.r = (p[0] * vr_inv) * sa + d.r * inv_sa;
                                    d.g = (p[1] * vg_inv) * sa + d.g * inv_sa;
                                    d.b = (p[2] * vb_inv) * sa + d.b * inv_sa;
                                    d.a = sa + d.a * inv_sa;
                                }
                            } else {
                                const float sa = pa * va_inv;
                                d.r = std::min(1.0f, (p[0] * vr_inv) * sa + d.r);
                                d.g = std::min(1.0f, (p[1] * vg_inv) * sa + d.g);
                                d.b = std::min(1.0f, (p[2] * vb_inv) * sa + d.b);
                                d.a = std::min(1.0f, sa + d.a);
                            }
                        }
                    }
                    return;
                }

                // Bilinear (Linear sampler) untoned Normal/Add fast path
                for (int py = py0; py < py1; ++py) {
                    const float v_raw = v_start + static_cast<float>(py - py0) * dv;
                    const float v = cmd.uv_repeat ? fract_pos(v_raw) : std::clamp(v_raw, vc0, vc1);
                    const float fy = v * fth - 0.5f;
                    const int iy0_raw = static_cast<int>(std::floor(fy));
                    const int y0i = cmd.uv_repeat ? wrap_i(iy0_raw, th) : std::clamp(iy0_raw, 0, th - 1);
                    const int y1i = cmd.uv_repeat ? wrap_i(iy0_raw + 1, th) : std::clamp(iy0_raw + 1, 0, th - 1);
                    const float ty = fy - static_cast<float>(iy0_raw);
                    const float ity = 1.0f - ty;
                    const std::uint8_t* srow0 =
                        surf->rgba + static_cast<std::size_t>(y0i) * static_cast<std::size_t>(tw) * 4u;
                    const std::uint8_t* srow1 =
                        surf->rgba + static_cast<std::size_t>(y1i) * static_cast<std::size_t>(tw) * 4u;
                    PremulPx* drow =
                        dst.px.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(dst.width);
                    float u_cur = u_start;
                    for (int px = px0; px < px1; ++px, u_cur += du) {
                        const float u = cmd.uv_repeat ? fract_pos(u_cur) : std::clamp(u_cur, uc0, uc1);
                        const float fx = u * ftw - 0.5f;
                        const int ix0_raw = static_cast<int>(std::floor(fx));
                        const int x0i = cmd.uv_repeat ? wrap_i(ix0_raw, tw) : std::clamp(ix0_raw, 0, tw - 1);
                        const int x1i = cmd.uv_repeat ? wrap_i(ix0_raw + 1, tw) : std::clamp(ix0_raw + 1, 0, tw - 1);
                        const std::uint8_t* p00 = srow0 + static_cast<std::size_t>(x0i) * 4u;
                        const std::uint8_t* p10 = srow0 + static_cast<std::size_t>(x1i) * 4u;
                        const std::uint8_t* p01 = srow1 + static_cast<std::size_t>(x0i) * 4u;
                        const std::uint8_t* p11 = srow1 + static_cast<std::size_t>(x1i) * 4u;
                        if ((p00[3] | p10[3] | p01[3] | p11[3]) == 0u) continue;
                        PremulPx& d = drow[static_cast<std::size_t>(px)];
                        const float tx = fx - static_cast<float>(ix0_raw);
                        const float w00 = (1.0f - tx) * ity;
                        const float w10 = tx * ity;
                        const float w01 = (1.0f - tx) * ty;
                        const float w11 = tx * ty;
                        const float tr = w00 * p00[0] + w10 * p10[0] + w01 * p01[0] + w11 * p11[0];
                        const float tg = w00 * p00[1] + w10 * p10[1] + w01 * p01[1] + w11 * p11[1];
                        const float tb = w00 * p00[2] + w10 * p10[2] + w01 * p01[2] + w11 * p11[2];
                        if (!add_blend) {
                            if ((p00[3] & p10[3] & p01[3] & p11[3]) == 255u && unit_tint && unit_alpha) {
                                d.r = tr * kInv;
                                d.g = tg * kInv;
                                d.b = tb * kInv;
                                d.a = 1.0f;
                            } else {
                                const float ta = w00 * p00[3] + w10 * p10[3] + w01 * p01[3] + w11 * p11[3];
                                const float sa = ta * va_inv;
                                const float inv_sa = 1.0f - sa;
                                d.r = (tr * vr_inv) * sa + d.r * inv_sa;
                                d.g = (tg * vg_inv) * sa + d.g * inv_sa;
                                d.b = (tb * vb_inv) * sa + d.b * inv_sa;
                                d.a = sa + d.a * inv_sa;
                            }
                        } else {
                            const float ta = w00 * p00[3] + w10 * p10[3] + w01 * p01[3] + w11 * p11[3];
                            const float sa = ta * va_inv;
                            d.r = std::min(1.0f, (tr * vr_inv) * sa + d.r);
                            d.g = std::min(1.0f, (tg * vg_inv) * sa + d.g);
                            d.b = std::min(1.0f, (tb * vb_inv) * sa + d.b);
                            d.a = std::min(1.0f, sa + d.a);
                        }
                    }
                }
                return;
            }

            // General axis-aligned path (toned, ColorMatrix, repeat, or non-Normal blend)
            // Normal, Add (One, One), and Screen are true no-ops when ta <= 0 (Multiply zeroes dst).
            const bool can_skip_zero_a =
                (cmd.shader == MvShaderKind::Quad &&
                 (cmd.blend == MvBlendMode::Normal || cmd.blend == MvBlendMode::Add ||
                  cmd.blend == MvBlendMode::Screen));
            for (int py = py0; py < py1; ++py) {
                const float fy = static_cast<float>(py) + 0.5f;
                const float tv = (fy - y0) * inv_h;
                const float v = v0 + (v1 - v0) * tv;
                PremulPx* row = dst.px.data() +
                                static_cast<std::size_t>(py) * static_cast<std::size_t>(dst.width);
                for (int px = px0; px < px1; ++px) {
                    const float fx = static_cast<float>(px) + 0.5f;
                    const float tu = (fx - x0) * inv_w;
                    const float u = u0 + (u1 - u0) * tu;
                    float tr = 1.0f, tg = 1.0f, tb = 1.0f, ta = 1.0f;
                    sample_surface(*surf, cmd, u, v, tr, tg, tb, ta);
                    if (can_skip_zero_a && ta <= 0.0f) continue;
                    const PremulPx frag = shade_fragment(cmd, tr, tg, tb, ta, vr, vg, vb, va);
                    blend_premul(row[static_cast<std::size_t>(px)], frag, cmd.blend);
                }
            }
            return;
        }
    }

    // General quad: two triangles (0, 1, 2) and (0, 2, 3) matching Deko3dBackend index order.
    rasterize_triangle(dst, cmd, surf, clip_x0, clip_y0, clip_x1, clip_y1, 0, 1, 2, vr, vg, vb, va);
    rasterize_triangle(dst, cmd, surf, clip_x0, clip_y0, clip_x1, clip_y1, 0, 2, 3, vr, vg, vb, va);
}

void clear_rect_cmd(LayerBuf& dst, const MvDrawCmd& cmd) noexcept {
    rhi::ScissorRect sc{};
    if (!rhi::compute_scissor_physical(cmd.clip_rect, static_cast<float>(dst.width),
                                       static_cast<float>(dst.height),
                                       static_cast<std::uint32_t>(dst.width),
                                       static_cast<std::uint32_t>(dst.height), sc)) {
        return;
    }
    const int y0 = static_cast<int>(sc.y);
    const int y1 = static_cast<int>(sc.y + sc.h);
    const int x0 = static_cast<int>(sc.x);
    const int x1 = static_cast<int>(sc.x + sc.w);
    for (int py = y0; py < y1; ++py) {
        PremulPx* row =
            dst.px.data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(dst.width);
        for (int px = x0; px < x1; ++px) {
            row[static_cast<std::size_t>(px)] = PremulPx{0.0f, 0.0f, 0.0f, 0.0f};
        }
    }
}

void pop_layer_cmd(LayerBuf& parent, const LayerBuf& child, const MvDrawCmd& cmd) noexcept {
    int x0 = 0, y0 = 0, x1 = parent.width, y1 = parent.height;
    if (cmd.clip_enabled) {
        rhi::ScissorRect sc{};
        if (!rhi::compute_scissor_physical(cmd.clip_rect, static_cast<float>(parent.width),
                                           static_cast<float>(parent.height),
                                           static_cast<std::uint32_t>(parent.width),
                                           static_cast<std::uint32_t>(parent.height), sc)) {
            return;
        }
        x0 = static_cast<int>(sc.x);
        y0 = static_cast<int>(sc.y);
        x1 = static_cast<int>(sc.x + sc.w);
        y1 = static_cast<int>(sc.y + sc.h);
    }

    const bool fast_premul_normal =
        (cmd.shader == MvShaderKind::Quad && cmd.tone.is_identity() &&
         cmd.blend == MvBlendMode::Normal && cmd.color.r == 255u && cmd.color.g == 255u &&
         cmd.color.b == 255u && cmd.color.a == 255u);
    if (fast_premul_normal) {
        for (int py = y0; py < y1; ++py) {
            const std::size_t off =
                static_cast<std::size_t>(py) * static_cast<std::size_t>(parent.width);
            const PremulPx* srow = child.px.data() + off;
            PremulPx* drow = parent.px.data() + off;
            for (int px = x0; px < x1; ++px) {
                const PremulPx& sp = srow[static_cast<std::size_t>(px)];
                if (sp.a <= 1e-6f) continue;
                PremulPx& d = drow[static_cast<std::size_t>(px)];
                if (sp.a >= 1.0f - 1e-6f) {
                    d = sp;
                } else {
                    const float inv_sa = 1.0f - sp.a;
                    d.r = std::clamp(sp.r + d.r * inv_sa, 0.0f, 1.0f);
                    d.g = std::clamp(sp.g + d.g * inv_sa, 0.0f, 1.0f);
                    d.b = std::clamp(sp.b + d.b * inv_sa, 0.0f, 1.0f);
                    d.a = std::clamp(sp.a + d.a * inv_sa, 0.0f, 1.0f);
                }
            }
        }
        return;
    }

    constexpr float kInv = 1.0f / 255.0f;
    const float vr = cmd.color.r * kInv;
    const float vg = cmd.color.g * kInv;
    const float vb = cmd.color.b * kInv;
    const float va = cmd.color.a * kInv;

    for (int py = y0; py < y1; ++py) {
        const std::size_t off =
            static_cast<std::size_t>(py) * static_cast<std::size_t>(parent.width);
        const PremulPx* srow = child.px.data() + off;
        PremulPx* drow = parent.px.data() + off;
        for (int px = x0; px < x1; ++px) {
            const PremulPx& sp = srow[static_cast<std::size_t>(px)];
            if (sp.a <= 1e-6f && cmd.shader != MvShaderKind::Tone) continue;
            float tr = 0.0f, tg = 0.0f, tb = 0.0f;
            if (sp.a > 1e-6f) {
                const float inv_a = 1.0f / sp.a;
                tr = std::clamp(sp.r * inv_a, 0.0f, 1.0f);
                tg = std::clamp(sp.g * inv_a, 0.0f, 1.0f);
                tb = std::clamp(sp.b * inv_a, 0.0f, 1.0f);
            }
            const PremulPx frag = shade_fragment(cmd, tr, tg, tb, sp.a, vr, vg, vb, va);
            if (frag.a <= 1e-6f && cmd.blend != MvBlendMode::Multiply) continue;
            blend_premul(drow[static_cast<std::size_t>(px)], frag, cmd.blend);
        }
    }
}

} // namespace

bool MvSoftwareRenderer::render(const MvRenderFrame& frame, vfs::RgbaImage& out,
                                std::string& err) {
    err.clear();
    if (frame.width <= 0 || frame.height <= 0 || frame.width > kMaxRenderDim ||
        frame.height > kMaxRenderDim) {
        err = "invalid render frame dimensions";
        return false;
    }

    constexpr float kInv = 1.0f / 255.0f;
    const float ca = frame.clear_color.a * kInv;
    const PremulPx clear_px{frame.clear_color.r * kInv * ca, frame.clear_color.g * kInv * ca,
                            frame.clear_color.b * kInv * ca, ca};

    std::vector<LayerBuf> layers;
    layers.reserve(4u);
    layers.emplace_back(frame.width, frame.height, clear_px);

    for (const MvDrawCmd& cmd : frame.commands) {
        switch (cmd.kind) {
        case MvDrawCmdKind::Quad:
            draw_quad_cmd(layers.back(), cmd, frame.surfaces);
            break;
        case MvDrawCmdKind::PushLayer:
            if (layers.size() >= kMaxLayerDepth) {
                err = "render layer stack overflow";
                return false;
            }
            layers.emplace_back(frame.width, frame.height, PremulPx{0.0f, 0.0f, 0.0f, 0.0f});
            break;
        case MvDrawCmdKind::ClearRect:
            clear_rect_cmd(layers.back(), cmd);
            break;
        case MvDrawCmdKind::PopLayer:
            if (layers.size() > 1u) {
                LayerBuf top = std::move(layers.back());
                layers.pop_back();
                pop_layer_cmd(layers.back(), top, cmd);
            }
            break;
        }
    }

    // Flush any unclosed layers safely onto base layer.
    while (layers.size() > 1u) {
        LayerBuf top = std::move(layers.back());
        layers.pop_back();
        MvDrawCmd def{};
        def.kind = MvDrawCmdKind::PopLayer;
        pop_layer_cmd(layers.back(), top, def);
    }

    const LayerBuf& base = layers.front();
    out.width = frame.width;
    out.height = frame.height;
    out.rgba.resize(static_cast<std::size_t>(frame.width) *
                    static_cast<std::size_t>(frame.height) * 4u);

    for (std::size_t i = 0u; i < base.px.size(); ++i) {
        const PremulPx& p = base.px[i];
        std::uint8_t* dst = out.rgba.data() + i * 4u;
        if (p.a <= 1e-6f) {
            dst[0] = dst[1] = dst[2] = dst[3] = 0u;
        } else {
            const float inv_a = 1.0f / p.a;
            dst[0] = float_to_u8(p.r * inv_a);
            dst[1] = float_to_u8(p.g * inv_a);
            dst[2] = float_to_u8(p.b * inv_a);
            dst[3] = float_to_u8(p.a);
        }
    }
    return true;
}

bool MvSoftwareRenderer::render_to_png_bytes(const MvRenderFrame& frame,
                                             std::vector<std::uint8_t>& out_png,
                                             std::string& err) {
    vfs::RgbaImage img{};
    if (!render(frame, img, err)) return false;
    return vfs::encode_png_bytes(img, out_png, err);
}

} // namespace winter::mv
