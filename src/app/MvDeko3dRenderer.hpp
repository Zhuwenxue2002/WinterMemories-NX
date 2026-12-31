#pragma once

#include "mv/MvTypes.hpp"
#include "rhi/Deko3dBackend.hpp"
#include "ui/Theme.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace winter::app {

struct CursorRenderState {
    bool visible = false;
    // 1..5 mapped 1:1 to MousePointerExtend url1..url5:
    //   1 -> img/pictures/icon.png  (default white arrow)
    //   2 -> img/pictures/icon3.png (Switch 10: camera)
    //   3 -> img/pictures/icon2.png (Switch 11: hotspot '!')
    //   4 -> img/pictures/icon4.png (Switch 25/78: skill follow / H-scene swap)
    //   5 -> img/pictures/icon5.png (Switch 8: character talk '...')
    int icon_index = 1;
    float logical_x = 0.0f; // [0..745]
    float logical_y = 0.0f; // [0..400]
};

struct MvRendererStats {
    std::uint64_t frames_rendered = 0u;
    std::uint64_t held_frames = 0u;
    std::uint64_t texture_uploads = 0u;
    std::uint64_t subrect_uploads = 0u;
    std::uint64_t subrect_bytes = 0u;
    std::uint64_t texture_reuses = 0u;
    std::uint64_t texture_recreations = 0u; // Recreated after Deko3D LRU eviction
    std::uint64_t idle_prunes = 0u;
    std::uint64_t destroyed_reclaims = 0u;
    std::uint64_t tiled_subquads = 0u;
    std::uint64_t layer_pushes = 0u;
    std::uint64_t clear_rects = 0u;
    std::uint64_t cursor_draws = 0u;
    std::uint64_t skipped_unready_texture_draws = 0u;
};

// Pure native Deko3D renderer consuming Phase 2 `mv::MvRenderFrame` directly on Core 0.
class MvDeko3dRenderer {
public:
    static constexpr std::uint32_t kMaxLayerDepth = 8u;
    static constexpr std::uint64_t kSurfaceIdlePruneFrames = 3600u;         // 60s steady-state retention
    static constexpr std::uint64_t kSurfacePressureIdlePruneFrames = 180u;  // >75% VRAM cap tightened window
    static constexpr int kCursorIconCount = 5;

    static constexpr std::string_view cursor_virtual_path(int icon_index) noexcept {
        switch (icon_index) {
        case 2:
            return "img/pictures/icon3.png"; // MousePointerExtend url2 (Switch 10 camera)
        case 3:
            return "img/pictures/icon2.png"; // MousePointerExtend url3 (Switch 11 hotspot '!')
        case 4:
            return "img/pictures/icon4.png"; // MousePointerExtend url4 (Switch 25/78 skill/swap)
        case 5:
            return "img/pictures/icon5.png"; // MousePointerExtend url5 (Switch 8 talk '...')
        case 1:
        default:
            return "img/pictures/icon.png";  // MousePointerExtend url1 (default)
        }
    }

    MvDeko3dRenderer() = default;
    ~MvDeko3dRenderer();

    MvDeko3dRenderer(const MvDeko3dRenderer&) = delete;
    MvDeko3dRenderer& operator=(const MvDeko3dRenderer&) = delete;

    // Binds to initialized Deko3dBackend (non-owning). Does NOT take ownership of `rhi`.
    bool init(rhi::Deko3dBackend& rhi, const ui::ThemePalette& pal);
    // Loads all 5 original cursor icons (`MousePointerExtend` exact slot map) via VFS
    // (`dynamic_lru=false`), auto-baking a 1px `pal_.cursor_halo` dark outline (`-1px` hotspot).
    // Missing icons degrade gracefully (fallback to icon 1 or minimalist ThemePalette pointer quad).
    bool load_cursor_icons(const vfs::RpgmvVfs& vfs);
    // Destroys all cached surface textures, offscreen layer RTs, and cursor textures.
    // Postcondition: every texture created by this renderer is destroyed (rhi.live_textures()==0).
    void shutdown();

    // Records a complete frame into an ALREADY-BEGUN `rhi.begin_frame(...)` pass:
    //   0. Reclaims `frame.destroyed_surfaces` immediately (BEFORE `hold_previous_frame` early-return)
    //   1. Syncs referenced `MvSurfaceView` textures by `(SurfaceId, dirty_gen)` + `is_texture_alive`
    //   2. Renders `frame.commands` into `scene_cur_` (`745x400` logical -> 1280x688 / 1920x1032 phys)
    //   3. Draws optional Switch virtual cursor inside the 745x400 stage (hotspot (0,0), Nearest)
    //   4. Calls `rhi.end_game_canvas()` + `rhi.present_game_canvas_fit()` (symmetric black bars)
    //   5. Prunes stale surface entries unused for > kSurfaceIdlePruneFrames
    bool render_frame(const mv::MvRenderFrame& frame, const CursorRenderState& cursor);

    // Explicitly drops all cached surfaces & layer RTs (e.g. scene reset / VRAM trim).
    void clear_caches();

    // Display mode switch (720p handheld <-> 1080p docked): destroys only display-resolution-
    // dependent offscreen layer RTs and resets `stats_.frames_rendered = 0` so the next frame
    // redraws `scene_cur_` cleanly at the new physical size, WITHOUT destroying live VRAM
    // texture `surfaces_` (or cursor textures).
    void on_display_mode_changed();

    // Bakes a high-contrast 1px outer outline (using `halo_color` from ThemePalette) into an
    // expanded `(w+2) x (h+2)` RGBA8 copy of an original cursor icon so it stays crisp on white UI.
    static void bake_cursor_outline_1px(const vfs::RgbaImage& src, rhi::Color4 halo_color,
                                        vfs::RgbaImage& out);

    [[nodiscard]] bool is_initialized() const noexcept { return rhi_ != nullptr; }
    [[nodiscard]] std::size_t cached_surface_count() const noexcept { return surfaces_.size(); }
    [[nodiscard]] std::size_t layer_rt_pool_size() const noexcept { return layer_rts_.size(); }
    [[nodiscard]] std::size_t loaded_cursor_count() const noexcept;
    [[nodiscard]] const MvRendererStats& stats() const noexcept;

private:
    struct CachedSurface {
        rhi::TextureHandle tex = 0u;
        rhi::TextureHandle prev_ready_tex = 0u; // Retained across oversized multi-frame upload until `tex` is gpu_ready
        std::uint64_t dirty_gen = 0u;
        int width = 0;
        int height = 0;
        std::uint64_t last_seen_frame = 0u;
    };

    struct LayerRt {
        rhi::TextureHandle tex = 0u;
        int width = 0;
        int height = 0;
    };

    struct CursorTex {
        rhi::TextureHandle tex = 0u;
        int width = 0;
        int height = 0;
        float offset_x = 0.0f;
        float offset_y = 0.0f;
    };

    rhi::TextureHandle ensure_surface(const mv::MvSurfaceView& view);
    rhi::TextureHandle ensure_layer_rt(std::size_t depth, int phys_w, int phys_h);
    void rebind_layer_target(std::size_t stack_depth, float logical_w, float logical_h,
                             rhi::Color4 clear_col, bool clear);
    void emit_quad(const mv::MvDrawCmd& cmd, rhi::TextureHandle tex, bool src_premul);
    void emit_tiled_quad(const mv::MvDrawCmd& cmd, rhi::TextureHandle tex);
    void draw_cursor(const CursorRenderState& cursor);
    void reclaim_destroyed_surfaces(const mv::MvRenderFrame& frame);
    void prune_idle_surfaces();

    rhi::Deko3dBackend* rhi_ = nullptr;
    ui::ThemePalette pal_ = ui::ThemePalette::dark();
    FlatMap<mv::SurfaceId, CachedSurface> surfaces_;
    std::vector<LayerRt> layer_rts_;
    std::array<CursorTex, kCursorIconCount> cursors_{};
    mutable MvRendererStats stats_{};
    std::uint64_t rhi_skipped_base_ = 0u;
};

} // namespace winter::app
