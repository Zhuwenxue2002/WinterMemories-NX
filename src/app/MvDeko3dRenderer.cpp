#include "app/MvDeko3dRenderer.hpp"

#include "vfs/MvImageDecoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace winter::app {

namespace {

constexpr int kMaxTilesPerAxis = 64;

inline void bilerp_quad_pos(const float pos[8], float s, float t, float& ox, float& oy) noexcept {
    const float top_x = pos[0] + (pos[2] - pos[0]) * s;
    const float top_y = pos[1] + (pos[3] - pos[1]) * s;
    const float bot_x = pos[6] + (pos[4] - pos[6]) * s;
    const float bot_y = pos[7] + (pos[5] - pos[7]) * s;
    ox = top_x + (bot_x - top_x) * t;
    oy = top_y + (bot_y - top_y) * t;
}

} // namespace

MvDeko3dRenderer::~MvDeko3dRenderer() { shutdown(); }

bool MvDeko3dRenderer::init(rhi::Deko3dBackend& rhi, const ui::ThemePalette& pal) {
    shutdown();
    if (!rhi.is_initialized()) return false;
    rhi_ = &rhi;
    pal_ = pal;
    stats_ = MvRendererStats{};
    rhi_skipped_base_ = rhi.skipped_unready_texture_draws();
    return true;
}

void MvDeko3dRenderer::bake_cursor_outline_1px(const vfs::RgbaImage& src, rhi::Color4 halo_color,
                                              vfs::RgbaImage& out) {
    out.width = 0;
    out.height = 0;
    out.rgba.clear();
    if (src.empty() || src.width <= 0 || src.height <= 0) return;

    const int sw = src.width;
    const int sh = src.height;
    const int dw = sw + 2;
    const int dh = sh + 2;
    out.width = dw;
    out.height = dh;
    out.rgba.assign(static_cast<std::size_t>(dw) * static_cast<std::size_t>(dh) * 4u, 0u);

    auto src_alpha = [&](int x, int y) noexcept -> std::uint8_t {
        if (x < 0 || y < 0 || x >= sw || y >= sh) return 0u;
        const std::size_t idx =
            (static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(x)) * 4u;
        return src.rgba[idx + 3u];
    };

    constexpr std::uint8_t kOpaqueThresh = 64u;
    for (int oy = 0; oy < dh; ++oy) {
        const int sy = oy - 1;
        for (int ox = 0; ox < dw; ++ox) {
            const int sx = ox - 1;
            const std::size_t dst_idx =
                (static_cast<std::size_t>(oy) * static_cast<std::size_t>(dw) + static_cast<std::size_t>(ox)) * 4u;

            const std::uint8_t sa = src_alpha(sx, sy);
            if (sa >= kOpaqueThresh) {
                const std::size_t src_idx =
                    (static_cast<std::size_t>(sy) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(sx)) * 4u;
                out.rgba[dst_idx + 0u] = src.rgba[src_idx + 0u];
                out.rgba[dst_idx + 1u] = src.rgba[src_idx + 1u];
                out.rgba[dst_idx + 2u] = src.rgba[src_idx + 2u];
                out.rgba[dst_idx + 3u] = src.rgba[src_idx + 3u];
                continue;
            }

            bool has_opaque_neighbor = false;
            for (int dy = -1; dy <= 1 && !has_opaque_neighbor; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    if (src_alpha(sx + dx, sy + dy) >= kOpaqueThresh) {
                        has_opaque_neighbor = true;
                        break;
                    }
                }
            }
            if (has_opaque_neighbor) {
                if (sa > 0u) {
                    // Composite faint anti-aliased edge pixel over the dark 1px halo.
                    const std::size_t src_idx =
                        (static_cast<std::size_t>(sy) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(sx)) * 4u;
                    const float fa = static_cast<float>(sa) / 255.0f;
                    const float ha = static_cast<float>(halo_color.a) / 255.0f;
                    const float out_a = fa + ha * (1.0f - fa);
                    const float inv_a = (out_a > 1e-4f) ? (1.0f / out_a) : 0.0f;
                    auto blend_ch = [&](std::uint8_t sc, std::uint8_t hc) noexcept -> std::uint8_t {
                        const float v = (static_cast<float>(sc) * fa +
                                         static_cast<float>(hc) * ha * (1.0f - fa)) * inv_a;
                        return static_cast<std::uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
                    };
                    out.rgba[dst_idx + 0u] = blend_ch(src.rgba[src_idx + 0u], halo_color.r);
                    out.rgba[dst_idx + 1u] = blend_ch(src.rgba[src_idx + 1u], halo_color.g);
                    out.rgba[dst_idx + 2u] = blend_ch(src.rgba[src_idx + 2u], halo_color.b);
                    out.rgba[dst_idx + 3u] = static_cast<std::uint8_t>(std::clamp(out_a * 255.0f + 0.5f, 0.0f, 255.0f));
                } else {
                    out.rgba[dst_idx + 0u] = halo_color.r;
                    out.rgba[dst_idx + 1u] = halo_color.g;
                    out.rgba[dst_idx + 2u] = halo_color.b;
                    out.rgba[dst_idx + 3u] = halo_color.a;
                }
            }
        }
    }
}

bool MvDeko3dRenderer::load_cursor_icons(const vfs::RpgmvVfs& vfs) {
    if (!rhi_ || !vfs.mounted()) return false;

    for (CursorTex& ct : cursors_) {
        if (ct.tex != 0u && rhi_->is_texture_alive(ct.tex)) {
            rhi_->destroy_texture(ct.tex);
        }
        ct = CursorTex{};
    }

    for (int i = 0; i < kCursorIconCount; ++i) {
        vfs::RgbaImage img{};
        std::string err;
        const std::string_view vpath = cursor_virtual_path(i + 1);
        if (!vfs::load_image_from_vfs(vfs, vpath, img, err) || img.empty()) {
            continue;
        }
        vfs::RgbaImage outlined{};
        bake_cursor_outline_1px(img, pal_.cursor_halo, outlined);
        const vfs::RgbaImage& upload_img = outlined.empty() ? img : outlined;
        const float off = outlined.empty() ? 0.0f : -1.0f;
        const rhi::TextureHandle h = rhi_->create_texture(
            upload_img.width, upload_img.height, rhi::TextureFormat::RGBA8, upload_img.rgba.data(),
            /*dynamic_lru=*/false);
        if (h != 0u) {
            cursors_[static_cast<std::size_t>(i)] =
                CursorTex{h, upload_img.width, upload_img.height, off, off};
        }
    }
    return loaded_cursor_count() > 0u;
}

std::size_t MvDeko3dRenderer::loaded_cursor_count() const noexcept {
    std::size_t n = 0u;
    for (const CursorTex& ct : cursors_) {
        if (ct.tex != 0u && (!rhi_ || rhi_->is_texture_alive(ct.tex))) ++n;
    }
    return n;
}

const MvRendererStats& MvDeko3dRenderer::stats() const noexcept {
    if (rhi_ && rhi_->is_initialized()) {
        const std::uint64_t cur = rhi_->skipped_unready_texture_draws();
        stats_.skipped_unready_texture_draws =
            (cur >= rhi_skipped_base_) ? (cur - rhi_skipped_base_) : cur;
    }
    return stats_;
}

void MvDeko3dRenderer::on_display_mode_changed() {
    if (rhi_) {
        for (LayerRt& rt : layer_rts_) {
            if (rt.tex != 0u && rhi_->is_texture_alive(rt.tex)) {
                rhi_->destroy_texture(rt.tex);
            }
        }
    }
    layer_rts_.clear();
    for (auto [id, cs] : surfaces_) {
        (void)id;
        cs.last_seen_frame = 0u;
    }
    stats_.frames_rendered = 0u;
}

void MvDeko3dRenderer::clear_caches() {
    if (rhi_) {
        for (const auto& [id, cs] : surfaces_) {
            (void)id;
            if (cs.tex != 0u && rhi_->is_texture_alive(cs.tex)) {
                rhi_->destroy_texture(cs.tex);
            }
            if (cs.prev_ready_tex != 0u && rhi_->is_texture_alive(cs.prev_ready_tex)) {
                rhi_->destroy_texture(cs.prev_ready_tex);
            }
        }
        for (LayerRt& rt : layer_rts_) {
            if (rt.tex != 0u && rhi_->is_texture_alive(rt.tex)) {
                rhi_->destroy_texture(rt.tex);
            }
        }
    }
    surfaces_.clear();
    layer_rts_.clear();
}

void MvDeko3dRenderer::shutdown() {
    // Capture final skipped-unready delta before detaching `rhi_`.
    (void)stats();
    clear_caches();
    if (rhi_) {
        for (CursorTex& ct : cursors_) {
            if (ct.tex != 0u && rhi_->is_texture_alive(ct.tex)) {
                rhi_->destroy_texture(ct.tex);
            }
            ct = CursorTex{};
        }
    } else {
        cursors_.fill(CursorTex{});
    }
    rhi_ = nullptr;
}

rhi::TextureHandle MvDeko3dRenderer::ensure_surface(const mv::MvSurfaceView& view) {
    if (!rhi_ || view.id == 0u || view.width <= 0 || view.height <= 0 || !view.rgba) {
        return 0u;
    }

    auto it = surfaces_.find(view.id);
    if (it != surfaces_.end()) {
        CachedSurface& cs = it->second;
        cs.last_seen_frame = stats_.frames_rendered;
        if (cs.prev_ready_tex != 0u &&
            (!rhi_->is_texture_alive(cs.prev_ready_tex) || rhi_->is_texture_gpu_ready(cs.tex))) {
            if (rhi_->is_texture_alive(cs.prev_ready_tex)) {
                rhi_->destroy_texture(cs.prev_ready_tex);
            }
            cs.prev_ready_tex = 0u;
        }
        if (cs.tex != 0u && rhi_->is_texture_alive(cs.tex)) {
            if (cs.width == view.width && cs.height == view.height) {
                if (cs.dirty_gen == view.dirty_gen) {
                    rhi_->touch_texture_lru(cs.tex);
                    ++stats_.texture_reuses;
                    return cs.tex;
                }
                mv::MvDirtyRect dirty{};
                if (view.dirty_rect_since(cs.dirty_gen, dirty)) {
                    if (dirty.empty()) {
                        cs.dirty_gen = view.dirty_gen;
                        rhi_->touch_texture_lru(cs.tex);
                        ++stats_.texture_reuses;
                        return cs.tex;
                    }
                    const int x0 = std::clamp(dirty.x, 0, view.width);
                    const int y0 = std::clamp(dirty.y, 0, view.height);
                    const int x1 = std::clamp(dirty.x + dirty.w, x0, view.width);
                    const int y1 = std::clamp(dirty.y + dirty.h, y0, view.height);
                    const int dw = x1 - x0;
                    const int dh = y1 - y0;
                    const std::uint64_t dirty_area =
                        static_cast<std::uint64_t>(dw) * static_cast<std::uint64_t>(dh);
                    const std::uint64_t full_area =
                        static_cast<std::uint64_t>(view.width) * static_cast<std::uint64_t>(view.height);
                    if (dw > 0 && dh > 0 && dirty_area * 100ULL < full_area * 60ULL) {
                        const std::size_t row_bytes = static_cast<std::size_t>(dw) * 4u;
                        const std::size_t src_stride = static_cast<std::size_t>(view.width) * 4u;
                        const std::size_t total_bytes = row_bytes * static_cast<std::size_t>(dh);
                        const std::uint8_t* src_top_left =
                            view.rgba + static_cast<std::size_t>(y0) * src_stride +
                            static_cast<std::size_t>(x0) * 4u;
                        rhi_->update_texture_subrect_strided(cs.tex, x0, y0, dw, dh, src_top_left,
                                                             src_stride);
                        cs.dirty_gen = view.dirty_gen;
                        ++stats_.texture_uploads;
                        ++stats_.subrect_uploads;
                        stats_.subrect_bytes += total_bytes;
                        return cs.tex;
                    }
                }
                rhi_->update_texture_full(cs.tex, view.rgba);
                cs.dirty_gen = view.dirty_gen;
                ++stats_.texture_uploads;
                return cs.tex;
            }
            // Resizing surface: retain previous gpu_ready texture only if incoming upload may
            // span multiple frames (adaptive chunk-row budget or total staging budget), preventing blink.
            const std::uint64_t incoming_bytes =
                static_cast<std::uint64_t>(view.width) * static_cast<std::uint64_t>(view.height) * 4ULL;
            const std::uint64_t one_frame_budget =
                (rhi_->dyn_capacity_bytes() > rhi_->mesh_reserve_bytes())
                    ? static_cast<std::uint64_t>(rhi_->dyn_capacity_bytes() - rhi_->mesh_reserve_bytes())
                    : 0ULL;
            const std::size_t row_bytes = static_cast<std::size_t>(view.width) * 4u;
            const std::uint32_t adaptive_rows = rhi::Deko3dBackend::compute_adaptive_chunk_rows(
                static_cast<std::size_t>(one_frame_budget), row_bytes);
            const bool may_span_frames =
                (static_cast<std::uint32_t>(view.height) > adaptive_rows) ||
                (incoming_bytes >= one_frame_budget);
            if (may_span_frames && rhi_->is_texture_gpu_ready(cs.tex)) {
                if (cs.prev_ready_tex != 0u && rhi_->is_texture_alive(cs.prev_ready_tex)) {
                    rhi_->destroy_texture(cs.prev_ready_tex);
                }
                cs.prev_ready_tex = cs.tex;
            } else {
                rhi_->destroy_texture(cs.tex);
            }
            cs.tex = 0u;
        } else {
            // Re-upload after Deko3D VRAM or descriptor-pressure LRU eviction.
            ++stats_.texture_recreations;
        }

        const rhi::TextureHandle nt = rhi_->create_texture(
            view.width, view.height, rhi::TextureFormat::RGBA8, view.rgba, /*dynamic_lru=*/true,
            /*allow_direct_upload=*/true);
        if (nt == 0u) return 0u;
        if (cs.prev_ready_tex != 0u && rhi_->is_texture_gpu_ready(nt)) {
            if (rhi_->is_texture_alive(cs.prev_ready_tex)) {
                rhi_->destroy_texture(cs.prev_ready_tex);
            }
            cs.prev_ready_tex = 0u;
        }
        cs.tex = nt;
        cs.dirty_gen = view.dirty_gen;
        cs.width = view.width;
        cs.height = view.height;
        ++stats_.texture_uploads;
        return nt;
    }

    const rhi::TextureHandle nt = rhi_->create_texture(
        view.width, view.height, rhi::TextureFormat::RGBA8, view.rgba, /*dynamic_lru=*/true,
        /*allow_direct_upload=*/true);
    if (nt == 0u) return 0u;
    CachedSurface cs{};
    cs.tex = nt;
    cs.dirty_gen = view.dirty_gen;
    cs.width = view.width;
    cs.height = view.height;
    cs.last_seen_frame = stats_.frames_rendered;
    surfaces_.insert_or_assign(view.id, cs);
    ++stats_.texture_uploads;
    return nt;
}

rhi::TextureHandle MvDeko3dRenderer::ensure_layer_rt(std::size_t depth, int phys_w, int phys_h) {
    if (!rhi_ || depth >= kMaxLayerDepth || phys_w <= 0 || phys_h <= 0) return 0u;
    if (layer_rts_.size() <= depth) {
        layer_rts_.resize(depth + 1u);
    }
    LayerRt& slot = layer_rts_[depth];
    if (slot.tex != 0u && rhi_->is_texture_alive(slot.tex) && slot.width == phys_w &&
        slot.height == phys_h) {
        return slot.tex;
    }
    if (slot.tex != 0u && rhi_->is_texture_alive(slot.tex)) {
        rhi_->destroy_texture(slot.tex);
    }
    slot = LayerRt{};
    const rhi::TextureHandle rt = rhi_->create_render_target(phys_w, phys_h, /*dynamic_lru=*/false);
    if (rt == 0u) return 0u;
    slot.tex = rt;
    slot.width = phys_w;
    slot.height = phys_h;
    return rt;
}

void MvDeko3dRenderer::rebind_layer_target(std::size_t stack_depth, float logical_w,
                                           float logical_h, rhi::Color4 clear_col, bool clear) {
    if (!rhi_) return;
    if (stack_depth == 0u) {
        rhi_->begin_game_canvas(logical_w, logical_h, clear_col, clear);
        return;
    }
    const std::size_t idx = stack_depth - 1u;
    if (idx < layer_rts_.size() && layer_rts_[idx].tex != 0u &&
        rhi_->is_texture_alive(layer_rts_[idx].tex)) {
        rhi_->begin_render_target(layer_rts_[idx].tex, logical_w, logical_h, clear_col, clear);
    } else {
        rhi_->begin_game_canvas(logical_w, logical_h, clear_col, clear);
    }
}

void MvDeko3dRenderer::emit_quad(const mv::MvDrawCmd& cmd, rhi::TextureHandle tex,
                                 bool src_premul) {
    if (!rhi_) return;
    rhi::MvQuadParams p{};
    p.shader = cmd.shader;
    p.blend = cmd.blend;
    p.filter = cmd.sampler; // Per-layer Linear / Nearest preserved verbatim
    p.is_solid = cmd.is_solid || (tex == 0u);
    p.tex = p.is_solid ? 0u : tex;
    std::memcpy(p.pos_xy, cmd.pos_xy, sizeof(p.pos_xy));
    std::memcpy(p.uv_xy, cmd.uv_xy, sizeof(p.uv_xy));
    std::memcpy(p.uv_clamp, cmd.uv_clamp, sizeof(p.uv_clamp));
    p.color = cmd.color;
    std::memcpy(p.tone, cmd.tone.tone, sizeof(p.tone));
    std::memcpy(p.blend_color, cmd.tone.blend_color, sizeof(p.blend_color));
    p.color_matrix = cmd.color_matrix;
    p.matrix_mix = cmd.matrix_mix;
    p.clip_enabled = cmd.clip_enabled;
    p.clip_rect = cmd.clip_rect;
    p.src_premultiplied = src_premul;
    rhi_->draw_mv_quad(p);
}

void MvDeko3dRenderer::emit_tiled_quad(const mv::MvDrawCmd& cmd, rhi::TextureHandle tex) {
    if (!rhi_) return;

    struct Slice {
        float param0;
        float param1;
        float uv0;
        float uv1;
    };

    auto build_slices = [](float u0, float u1, float clamp_min, float clamp_max,
                           std::vector<Slice>& out) {
        out.clear();
        const float span_c = (clamp_max > clamp_min) ? (clamp_max - clamp_min) : 1.0f;
        const float du = u1 - u0;
        if (std::fabs(du) < 1e-5f) {
            const float fu = u0 - std::floor(u0);
            const float lu = std::clamp(clamp_min + fu * span_c, 0.0f, 1.0f);
            out.push_back(Slice{0.0f, 1.0f, lu, lu});
            return;
        }
        const float lo = std::min(u0, u1);
        const float hi = std::max(u0, u1);
        int t_start = static_cast<int>(std::floor(lo));
        int t_end = static_cast<int>(std::ceil(hi));
        if (t_end <= t_start) t_end = t_start + 1;
        if (t_end - t_start > kMaxTilesPerAxis) {
            t_end = t_start + kMaxTilesPerAxis;
        }
        out.reserve(static_cast<std::size_t>(t_end - t_start));
        for (int ti = t_start; ti < t_end; ++ti) {
            const float ua = std::max(lo, static_cast<float>(ti));
            const float ub = std::min(hi, static_cast<float>(ti + 1));
            if (ub - ua <= 1e-6f) continue;
            float p0 = (ua - u0) / du;
            float p1 = (ub - u0) / du;
            float lu0 = ua - static_cast<float>(ti);
            float lu1 = ub - static_cast<float>(ti);
            if (p0 > p1) {
                std::swap(p0, p1);
                std::swap(lu0, lu1);
            }
            p0 = std::clamp(p0, 0.0f, 1.0f);
            p1 = std::clamp(p1, 0.0f, 1.0f);
            lu0 = std::clamp(clamp_min + std::clamp(lu0, 0.0f, 1.0f) * span_c, 0.0f, 1.0f);
            lu1 = std::clamp(clamp_min + std::clamp(lu1, 0.0f, 1.0f) * span_c, 0.0f, 1.0f);
            out.push_back(Slice{p0, p1, lu0, lu1});
        }
        if (out.empty()) {
            const float fu0 = u0 - std::floor(u0);
            const float fu1 = u1 - std::floor(u1);
            out.push_back(Slice{0.0f, 1.0f,
                                std::clamp(clamp_min + fu0 * span_c, 0.0f, 1.0f),
                                std::clamp(clamp_min + fu1 * span_c, 0.0f, 1.0f)});
        }
    };

    std::vector<Slice> u_slices;
    std::vector<Slice> v_slices;
    build_slices(cmd.uv_xy[0], cmd.uv_xy[2], cmd.uv_clamp[0], cmd.uv_clamp[2], u_slices);
    build_slices(cmd.uv_xy[1], cmd.uv_xy[7], cmd.uv_clamp[1], cmd.uv_clamp[3], v_slices);

    for (const Slice& vs : v_slices) {
        for (const Slice& us : u_slices) {
            mv::MvDrawCmd sub = cmd;
            sub.uv_repeat = false;
            bilerp_quad_pos(cmd.pos_xy, us.param0, vs.param0, sub.pos_xy[0], sub.pos_xy[1]);
            bilerp_quad_pos(cmd.pos_xy, us.param1, vs.param0, sub.pos_xy[2], sub.pos_xy[3]);
            bilerp_quad_pos(cmd.pos_xy, us.param1, vs.param1, sub.pos_xy[4], sub.pos_xy[5]);
            bilerp_quad_pos(cmd.pos_xy, us.param0, vs.param1, sub.pos_xy[6], sub.pos_xy[7]);
            sub.uv_xy[0] = us.uv0; sub.uv_xy[1] = vs.uv0;
            sub.uv_xy[2] = us.uv1; sub.uv_xy[3] = vs.uv0;
            sub.uv_xy[4] = us.uv1; sub.uv_xy[5] = vs.uv1;
            sub.uv_xy[6] = us.uv0; sub.uv_xy[7] = vs.uv1;
            sub.uv_clamp[0] = std::min(us.uv0, us.uv1);
            sub.uv_clamp[1] = std::min(vs.uv0, vs.uv1);
            sub.uv_clamp[2] = std::max(us.uv0, us.uv1);
            sub.uv_clamp[3] = std::max(vs.uv0, vs.uv1);
            emit_quad(sub, tex, false);
            ++stats_.tiled_subquads;
        }
    }
}

void MvDeko3dRenderer::draw_cursor(const CursorRenderState& cursor) {
    if (!rhi_ || !cursor.visible) return;
    const int slot_idx = std::clamp(cursor.icon_index, 1, kCursorIconCount) - 1;
    CursorTex ct = cursors_[static_cast<std::size_t>(slot_idx)];
    if (ct.tex == 0u || !rhi_->is_texture_alive(ct.tex)) {
        ct = cursors_[0];
    }

    const rhi::RectF unit_uv{0.0f, 0.0f, 1.0f, 1.0f};
    if (ct.tex != 0u && rhi_->is_texture_alive(ct.tex) && ct.width > 0 && ct.height > 0) {
        const rhi::RectF dst{cursor.logical_x + ct.offset_x, cursor.logical_y + ct.offset_y,
                             static_cast<float>(ct.width), static_cast<float>(ct.height)};
        rhi_->draw_quad(dst, unit_uv, ct.tex, pal_.white_pure, false, rhi::SamplerFilter::Nearest);
    } else {
        // Minimalist ThemePalette fallback pointer when icon PNGs are absent (0 bare Color4).
        const rhi::RectF outer{cursor.logical_x, cursor.logical_y, 12.0f, 12.0f};
        const rhi::RectF inner{cursor.logical_x + 2.0f, cursor.logical_y + 2.0f, 8.0f, 8.0f};
        rhi_->draw_quad(outer, unit_uv, 0u, pal_.cursor_outline, false, rhi::SamplerFilter::Nearest);
        rhi_->draw_quad(inner, unit_uv, 0u, pal_.cursor_fill, false, rhi::SamplerFilter::Nearest);
    }
    ++stats_.cursor_draws;
}

void MvDeko3dRenderer::reclaim_destroyed_surfaces(const mv::MvRenderFrame& frame) {
    if (!rhi_ || frame.destroyed_surfaces.empty() || surfaces_.empty()) return;
    const bool will_hold_previous = frame.hold_previous_frame && stats_.frames_rendered > 0u;
    for (mv::SurfaceId sid : frame.destroyed_surfaces) {
        if (sid == 0u) continue;
        // Defensive guard: never destroy a surface actively referenced in this frame.
        if (!will_hold_previous && frame.surfaces.contains(sid)) continue;
        auto it = surfaces_.find(sid);
        if (it == surfaces_.end()) continue;
        const rhi::TextureHandle tex = it->second.tex;
        const rhi::TextureHandle prev_ready = it->second.prev_ready_tex;
        if (tex != 0u && rhi_->is_texture_alive(tex)) {
            rhi_->destroy_texture(tex);
        }
        if (prev_ready != 0u && rhi_->is_texture_alive(prev_ready)) {
            rhi_->destroy_texture(prev_ready);
        }
        surfaces_.erase(it);
        ++stats_.destroyed_reclaims;
    }
}

void MvDeko3dRenderer::prune_idle_surfaces() {
    if (!rhi_ || surfaces_.empty()) return;
    const std::size_t cap = rhi_->dynamic_vram_cap_bytes();
    const bool high_vram = (cap > 0u) && (rhi_->dynamic_vram_bytes() > (cap * 3u) / 4u);
    const std::uint64_t idle_window =
        high_vram ? kSurfacePressureIdlePruneFrames : kSurfaceIdlePruneFrames;

    std::vector<mv::SurfaceId> stale;
    for (const auto& [id, cs] : surfaces_) {
        if (stats_.frames_rendered > cs.last_seen_frame + idle_window) {
            stale.push_back(id);
        }
    }
    for (mv::SurfaceId id : stale) {
        auto it = surfaces_.find(id);
        if (it != surfaces_.end()) {
            if (it->second.tex != 0u && rhi_->is_texture_alive(it->second.tex)) {
                rhi_->destroy_texture(it->second.tex);
            }
            if (it->second.prev_ready_tex != 0u && rhi_->is_texture_alive(it->second.prev_ready_tex)) {
                rhi_->destroy_texture(it->second.prev_ready_tex);
            }
            surfaces_.erase(it);
            ++stats_.idle_prunes;
        }
    }
}

bool MvDeko3dRenderer::render_frame(const mv::MvRenderFrame& frame,
                                   const CursorRenderState& cursor) {
    if (!rhi_ || !rhi_->is_initialized()) return false;
    // 0. Drain JS-destroyed surfaces immediately BEFORE any `hold_previous_frame` early-return.
    //    `hold_previous_frame` only presents `scene_cur_` (composited RT) and Deko3dBackend
    //    retires textures behind DkFence, so reclaiming individual surface textures is safe.
    reclaim_destroyed_surfaces(frame);
    if (frame.hold_previous_frame && stats_.frames_rendered > 0u) {
        ++stats_.frames_rendered;
        ++stats_.held_frames;
        rhi_->present_game_canvas_fit();
        prune_idle_surfaces();
        return true;
    }
    ++stats_.frames_rendered;

    const float log_w = static_cast<float>(std::max(frame.width, 1));
    const float log_h = static_cast<float>(std::max(frame.height, 1));

    // 1. Sync every referenced surface BEFORE recording draw commands so Deko3D mid-frame flush
    //    uploads any updated/recreated canvases prior to execute_draw_list().
    for (const auto& [sid, view] : frame.surfaces) {
        (void)sid;
        (void)ensure_surface(view);
    }

    // 2. Bind primary 745x400 offscreen canvas (physical 1280x688 handheld / 1920x1032 docked).
    rhi_->begin_game_canvas(log_w, log_h, frame.clear_color, /*clear=*/true);
    const int phys_w = static_cast<int>(rhi_->scene_physical_width());
    const int phys_h = static_cast<int>(rhi_->scene_physical_height());

    std::size_t layer_depth = 0u;
    std::size_t overflow_pushes = 0u;

    for (const mv::MvDrawCmd& cmd : frame.commands) {
        switch (cmd.kind) {
        case mv::MvDrawCmdKind::Quad: {
            rhi::TextureHandle tex = 0u;
            if (!cmd.is_solid && cmd.surface != 0u) {
                auto it = surfaces_.find(cmd.surface);
                if (it == surfaces_.end() || it->second.tex == 0u ||
                    !rhi_->is_texture_alive(it->second.tex)) {
                    break;
                }
                tex = it->second.tex;
                // Anti-flicker guard: if a multi-frame replacement texture is still streaming
                // and a prior gpu_ready texture is cached, keep drawing the prior texture cleanly.
                if (!rhi_->is_texture_gpu_ready(tex) &&
                    it->second.prev_ready_tex != 0u &&
                    rhi_->is_texture_gpu_ready(it->second.prev_ready_tex)) {
                    tex = it->second.prev_ready_tex;
                }
            }
            if (!cmd.is_solid && tex != 0u && cmd.uv_repeat) {
                emit_tiled_quad(cmd, tex);
            } else {
                emit_quad(cmd, tex, false);
            }
            break;
        }
        case mv::MvDrawCmdKind::PushLayer: {
            if (layer_depth >= kMaxLayerDepth) {
                ++overflow_pushes;
                break;
            }
            const rhi::TextureHandle rt = ensure_layer_rt(layer_depth, phys_w, phys_h);
            if (rt == 0u) {
                ++overflow_pushes;
                break;
            }
            ++layer_depth;
            ++stats_.layer_pushes;
            rhi_->begin_render_target(rt, log_w, log_h, pal_.transparent, /*clear=*/true);
            break;
        }
        case mv::MvDrawCmdKind::ClearRect: {
            rhi_->clear_render_target_rect(cmd.clip_rect, pal_.transparent);
            ++stats_.clear_rects;
            break;
        }
        case mv::MvDrawCmdKind::PopLayer: {
            if (overflow_pushes > 0u) {
                --overflow_pushes;
                break;
            }
            if (layer_depth == 0u) break;
            const std::size_t popped_idx = layer_depth - 1u;
            const rhi::TextureHandle src_rt =
                (popped_idx < layer_rts_.size()) ? layer_rts_[popped_idx].tex : 0u;
            --layer_depth;
            // Rebind parent RT (or scene_cur_ at depth 0) WITHOUT clearing existing contents!
            rebind_layer_target(layer_depth, log_w, log_h, pal_.transparent, /*clear=*/false);
            if (src_rt != 0u && rhi_->is_texture_alive(src_rt)) {
                mv::MvDrawCmd comp = cmd;
                comp.kind = mv::MvDrawCmdKind::Quad;
                comp.is_solid = false;
                comp.sampler = mv::MvSamplerMode::Linear;
                comp.uv_repeat = false;
                comp.pos_xy[0] = 0.0f;  comp.pos_xy[1] = 0.0f;
                comp.pos_xy[2] = log_w; comp.pos_xy[3] = 0.0f;
                comp.pos_xy[4] = log_w; comp.pos_xy[5] = log_h;
                comp.pos_xy[6] = 0.0f;  comp.pos_xy[7] = log_h;
                comp.uv_xy[0] = 0.0f; comp.uv_xy[1] = 0.0f;
                comp.uv_xy[2] = 1.0f; comp.uv_xy[3] = 0.0f;
                comp.uv_xy[4] = 1.0f; comp.uv_xy[5] = 1.0f;
                comp.uv_xy[6] = 0.0f; comp.uv_xy[7] = 1.0f;
                comp.uv_clamp[0] = 0.0f; comp.uv_clamp[1] = 0.0f;
                comp.uv_clamp[2] = 1.0f; comp.uv_clamp[3] = 1.0f;
                // src_premultiplied=true: offscreen RT holds premultiplied pixels; unpremultiply
                // in mv_{quad,tone}_fsh so semi-transparent WindowLayer backs never double-darken!
                emit_quad(comp, src_rt, /*src_premul=*/true);
            }
            break;
        }
        }
    }

    // Defensive recovery if a frame ever had an unbalanced PushLayer.
    if (layer_depth > 0u) {
        rebind_layer_target(0u, log_w, log_h, pal_.transparent, /*clear=*/false);
    }

    // 3. Draw Switch virtual pointer inside the 745x400 logical canvas (never bleeds into black bars).
    draw_cursor(cursor);

    // 4. Close game canvas and present strictly aspect-fit centred (720p {0,16,1280,688}, 1080p {0,24,1920,1032}).
    rhi_->end_game_canvas();
    rhi_->present_game_canvas_fit();

    // 5. Evict idle surface cache entries unused for > kSurfaceIdlePruneFrames.
    prune_idle_surfaces();
    return true;
}

} // namespace winter::app
