#pragma once

#include "rhi/Types2D.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __SWITCH__
#include <deko3d.h>
#include <switch.h>
#endif

namespace winter::rhi {

// Pure Native Nintendo Switch Deko3D GM20B SM53 Renderer (+ Host Headless Mock for ASan/UBSan testing):
// - Pre-allocated 1920x1080 swapchain + live dkSwapchainSetCrop (720p handheld / 1080p docked)
// - 745x400 (1.8625:1) RPG Maker MV logical game canvas rendered at the aspect-fit physical size
//   (1280x688 handheld / 1920x1032 docked) and presented centred with symmetric black bars
//   ({0,16,1280,688} @ 720p, {0,24,1920,1032} @ 1080p; zero stretch)
// - Dual sampler descriptors (Slot 0 = Linear, Slot 1 = Nearest) selectable per draw / per layer
// - 5 zero-spill SM53 shaders (UI sprite pair + MV quad pair + MV ToneFilter colour matrix),
//   MV Normal/Add/Multiply/Screen premultiplied blending + optional window-mask scissor
// - Applet-safe dynamic staging (24 MiB Full-RAM / 4 MiB Applet; 2 MiB Full-RAM / 512 KiB Applet mesh reserve)
// - Adaptive row-chunked staging uploads (bounded by staging_budget / (row_bytes * 2) and
//   kMaxUploadChunkRows = 2048), multi-chunk Frame-0 direct upload when fitting in staging, + gpu_ready guard
// - GM20B non-coherent L2 hardening: GpuUncached CPU-written blocks, Full L2/Shader/Desc/Image barriers,
//   and per-texture same-frame CopyBufferToImage WAW serialization barrier
// - deko3d 0.5.0 h <= 8 DkTileSize_OneGob layout fix preventing narrow HUD bar block corruption
// - Mid-frame upload flush right before execute_draw_list so mid-frame glyphs render same-frame
// - Consecutive MvQuad state-compatible batch merging (minimizes Deko3D draw/UBO overhead)
// - Deferred mid-frame handle erasure + DkFence-retired teardown (0 white-block evictions, 0 leaks)
// - Dual-trigger LRU eviction on dynamic VRAM cap (320 MiB Full-RAM / 64 MiB Applet) AND 2048 descriptors
// - Maxwell HwCompression on pure GPU offscreen targets (`scene_cur_` & `layer_rts_`; never on upload textures)
// - Single-copy strided in-frame subrect direct upload (`update_texture_subrect_strided`)
class Deko3dBackend {
public:
    static constexpr std::uint32_t kMaxSwapW = 1920u;
    static constexpr std::uint32_t kMaxSwapH = 1080u;
    static constexpr std::uint32_t kSceneMaxW = 1920u;
    static constexpr std::uint32_t kSceneMaxH = 1080u;
    static constexpr float kCanvasW = 745.0f; // RPG Maker MV (YEP_CoreEngine) logical canvas
    static constexpr float kCanvasH = 400.0f;
    static constexpr std::uint32_t kMaxTextureDim = 16384u;
    static constexpr std::uint32_t kMaxUploadChunkRows = 2048u; // absolute upper bound per staging copy
    static constexpr float kLogicalW = 1280.0f;
    static constexpr float kLogicalH = 720.0f;

    static constexpr std::uint32_t kFullDynBytes = 24u * 1024u * 1024u;
    static constexpr std::uint32_t kAppletDynBytes = 4u * 1024u * 1024u;
    static constexpr std::uint32_t kFullMeshReserveBytes = 2u * 1024u * 1024u;
    static constexpr std::uint32_t kAppletMeshReserveBytes = 512u * 1024u;
    static constexpr std::uint32_t kMeshReserveBytes = kFullMeshReserveBytes;
    static constexpr std::uint32_t kMidFrameUploadReserveBytes = 256u * 1024u;
    // GM20B non-coherent L2 & PIXI/Porter-Duff additive blend contract flags (verified by unit tests).
    static constexpr bool kCpuWrittenBlocksUseGpuUncached = true;
    static constexpr bool kDescriptorBarrierInvalidatesL2AndShader = true;
    static constexpr bool kUploadBarrierInvalidatesL2AndShader = true;
    static constexpr bool kMvAddUsesOneOne = true;

    enum class BlendFactorTag : std::uint8_t {
        Zero = 0,
        One,
        SrcAlpha,
        InvSrcAlpha,
        DstAlpha,
        DstColor,
        InvSrcColor,
    };

    struct MvBlendFactors {
        BlendFactorTag src_color = BlendFactorTag::One;
        BlendFactorTag dst_color = BlendFactorTag::InvSrcAlpha;
        BlendFactorTag src_alpha = BlendFactorTag::One;
        BlendFactorTag dst_alpha = BlendFactorTag::InvSrcAlpha;

        constexpr bool operator==(const MvBlendFactors&) const noexcept = default;
    };

    // Single source of truth for premultiplied-alpha MV fixed-function blend factors
    // (consumed directly by Switch Deko3D execute_mv_quad_cmd and verified by host unit tests).
    // Fragment shaders (`mv_quad_fsh.glsl`, `mv_tone_fsh.glsl`) output premultiplied (rgb * a, a):
    //   Normal   : (One, InvSrcAlpha, One, InvSrcAlpha)
    //   Add      : (One, One, One, One) — exact Porter-Duff `lighter` on transparent RTs & opaque canvas
    //   Multiply : (DstColor, InvSrcAlpha, DstAlpha, InvSrcAlpha)
    //   Screen   : (One, InvSrcColor, One, InvSrcAlpha)
    static constexpr MvBlendFactors mv_blend_factors(MvBlend b) noexcept {
        switch (b) {
        case MvBlend::Normal:
            return MvBlendFactors{BlendFactorTag::One, BlendFactorTag::InvSrcAlpha,
                                  BlendFactorTag::One, BlendFactorTag::InvSrcAlpha};
        case MvBlend::Add:
            return MvBlendFactors{BlendFactorTag::One, BlendFactorTag::One,
                                  BlendFactorTag::One, BlendFactorTag::One};
        case MvBlend::Multiply:
            return MvBlendFactors{BlendFactorTag::DstColor, BlendFactorTag::InvSrcAlpha,
                                  BlendFactorTag::DstAlpha, BlendFactorTag::InvSrcAlpha};
        case MvBlend::Screen:
            return MvBlendFactors{BlendFactorTag::One, BlendFactorTag::InvSrcColor,
                                  BlendFactorTag::One, BlendFactorTag::InvSrcAlpha};
        }
        return MvBlendFactors{BlendFactorTag::One, BlendFactorTag::InvSrcAlpha,
                              BlendFactorTag::One, BlendFactorTag::InvSrcAlpha};
    }
    static constexpr std::size_t kFullDynamicVramCapBytes = 320u * 1024u * 1024u;
    static constexpr std::size_t kAppletDynamicVramCapBytes = 64u * 1024u * 1024u;
    static constexpr std::size_t kDynamicVramCapBytes = kFullDynamicVramCapBytes;
    // Two-tier GPU image DkMemBlock slab pool:
    // - Small tier (<= 256 KiB aligned): 8 MiB Full-RAM / 4 MiB Applet (isolates persistent UI/glyphs)
    // - Large tier (> 256 KiB up to large_slab/2): 32 MiB Full-RAM / 16 MiB Applet
    // - Oversized (> large_slab/2): dedicated DkMemBlock fallback
    // - Committed slab backing cap: 384 MiB Full-RAM / 64 MiB Applet (prevents long-run Applet OOM)
    static constexpr std::uint32_t kSmallImageSlabThresholdBytes = 256u * 1024u;
    static constexpr std::uint32_t kFullSmallImageSlabBytes = 8u * 1024u * 1024u;
    static constexpr std::uint32_t kAppletSmallImageSlabBytes = 4u * 1024u * 1024u;
    static constexpr std::uint32_t kFullLargeImageSlabBytes = 32u * 1024u * 1024u;
    static constexpr std::uint32_t kAppletLargeImageSlabBytes = 16u * 1024u * 1024u;
    static constexpr std::uint32_t kFullImageSlabBytes = kFullLargeImageSlabBytes;
    static constexpr std::uint32_t kAppletImageSlabBytes = kAppletLargeImageSlabBytes;
    static constexpr std::size_t kFullCommittedSlabCapBytes = 384u * 1024u * 1024u;
    static constexpr std::size_t kAppletCommittedSlabCapBytes = 64u * 1024u * 1024u;
    static constexpr std::size_t kMaxImageSlabs = 24u;
    static constexpr std::uint32_t kMaxDescs = 2048u;
    static constexpr std::uint32_t kDynDescBase = 2u;
    static constexpr std::size_t kDescriptorPressureThreshold = 16u;
    static constexpr std::size_t kDescriptorFrameHeadroom = 128u;

    Deko3dBackend() = default;
    ~Deko3dBackend();

    Deko3dBackend(const Deko3dBackend&) = delete;
    Deko3dBackend& operator=(const Deko3dBackend&) = delete;

    bool init(const std::string& shaders_dir, int init_phys_w, int init_phys_h,
              bool full_ram_mode, std::string& out_error);
    void shutdown();
    void wait_idle();

    void set_display_crop(int phys_w, int phys_h);
    int physical_width() const noexcept { return static_cast<int>(render_w_); }
    int physical_height() const noexcept { return static_cast<int>(render_h_); }
    bool is_initialized() const noexcept { return initialized_; }
    bool is_full_ram_mode() const noexcept { return full_ram_mode_; }
    std::uint32_t max_texture_size() const noexcept { return kMaxTextureDim; }
    std::uint32_t dyn_capacity_bytes() const noexcept { return dyn_capacity_; }
    std::uint32_t mesh_reserve_bytes() const noexcept {
        return full_ram_mode_ ? kFullMeshReserveBytes : kAppletMeshReserveBytes;
    }
    std::size_t dynamic_vram_bytes() const noexcept { return dynamic_vram_bytes_; }
    std::size_t dynamic_vram_cap_bytes() const noexcept { return vram_cap_bytes_; }
    std::size_t live_textures() const noexcept { return textures_.size(); }
    std::size_t retired_textures() const noexcept;
    std::size_t pending_upload_count() const noexcept { return pending_uploads_.size(); }
    std::size_t free_descriptor_count() const noexcept { return free_descs_.size(); }
    std::size_t descriptor_frame_headroom() const noexcept;
    std::uint64_t frame_index() const noexcept { return frame_index_; }
    std::uint32_t scene_physical_width() const noexcept { return active_scene_phys_w_; }
    std::uint32_t scene_physical_height() const noexcept { return active_scene_phys_h_; }
    static constexpr std::uint32_t sampler_descriptor_count() noexcept { return kSamplerSlotCount; }

    // Upstream deko3d 0.5.0 `dkImageLayoutInitialize` auto-selects tile_h=1 (2 GOBs / 16 rows)
    // for 2D block-linear heights 6..8 while `calcLevelOffset` and Tegra Maxwell TIC hardware
    // auto-shrink to tile_h=0 (1 GOB / 8 rows). Level-0 `dkCmdBufCopyBufferToImage` skips the
    // mip-shrink loop and writes at 2-GOB stride, leaving every odd 16px (64B) GOB column
    // unwritten and overflowing the allocated DkMemBlock. Forcing `DkTileSize_OneGob` for
    // h <= 8 aligns ImageLayout, CopyEngine DMA, and Maxwell TIC 1:1.
    static constexpr bool needs_one_gob_tile_fix(int h) noexcept { return h > 0 && h <= 8; }

    // Adaptive upload chunk-row ceiling derived from the active staging budget:
    //   max_rows = clamp(staging_budget / (row_bytes * 2), 1, kMaxUploadChunkRows)
    // Ensures wide/tall textures such as Parallax_01c (2493x2600) and Desert2 (3326x700) upload
    // cleanly in both Full-RAM (24 MiB staging) and Applet (4 MiB staging) modes without starving
    // mid-frame glyph uploads or overflowing the staging ring.
    static constexpr std::uint32_t compute_adaptive_chunk_rows(
        std::size_t staging_budget_bytes, std::size_t row_bytes) noexcept {
        if (row_bytes == 0u) return 1u;
        const std::size_t denom = row_bytes * 2u;
        const std::size_t raw = (denom > 0u) ? (staging_budget_bytes / denom) : 1u;
        return static_cast<std::uint32_t>(
            std::clamp<std::size_t>(raw, 1u, static_cast<std::size_t>(kMaxUploadChunkRows)));
    }

    // Fits a logical canvas aspect into the physical output via compute_aspect_fit_viewport
    // (745x400 -> 1280x688 / 1920x1032), clamped to the kSceneMaxW x kSceneMaxH offscreen target.
    static void compute_canvas_physical(float logical_w, float logical_h,
                                        std::uint32_t render_w, std::uint32_t render_h,
                                        std::uint32_t& out_w, std::uint32_t& out_h) noexcept;

    // Diagnostic telemetry (used by host tests & Switch diagnostics)
    std::uint64_t total_uploaded_chunks() const noexcept { return total_uploaded_chunks_; }
    std::uint64_t total_uploaded_bytes() const noexcept { return total_uploaded_bytes_; }
    std::uint64_t total_lru_evictions() const noexcept { return total_lru_evictions_; }
    std::uint64_t missing_texture_draw_count() const noexcept { return missing_texture_draw_count_; }
    std::uint64_t mid_frame_flushed_uploads() const noexcept { return mid_frame_flushed_uploads_; }
    std::uint32_t max_upload_chunk_rows() const noexcept { return max_upload_chunk_rows_; }
    // Per-sampler executed draw counters (Slot 0 Linear / Slot 1 Nearest)
    std::uint64_t linear_draw_count() const noexcept { return sampler_draws_[0]; }
    std::uint64_t nearest_draw_count() const noexcept { return sampler_draws_[1]; }
    // MV quad diagnostics: draws per blend mode, ToneFilter matrix draws and scissor-clipped draws
    std::uint64_t mv_blend_draw_count(MvBlend b) const noexcept {
        return mv_blend_draws_[static_cast<std::size_t>(b) & 3u];
    }
    std::uint64_t mv_tone_draw_count() const noexcept { return mv_tone_draws_; }
    std::uint64_t mv_clipped_draw_count() const noexcept { return mv_clipped_draws_; }
    std::uint64_t mv_clear_rect_draw_count() const noexcept { return mv_clear_rect_draws_; }
    std::uint64_t mv_premul_draw_count() const noexcept { return mv_premul_draws_; }
    std::uint64_t rt_noclear_rebind_count() const noexcept { return rt_noclear_rebinds_; }
    std::uint64_t mv_batched_quad_merges() const noexcept { return mv_batched_quad_merges_; }
    std::uint64_t skipped_unready_texture_draws() const noexcept { return skipped_unready_draws_; }
    std::uint64_t direct_subrect_uploads() const noexcept { return direct_subrect_uploads_; }
    std::uint64_t direct_create_uploads() const noexcept { return direct_create_uploads_; }
    std::uint64_t coalesced_upload_barriers() const noexcept { return coalesced_upload_barriers_; }
    std::uint64_t same_frame_copy_barriers() const noexcept { return same_frame_copy_barriers_; }
    std::size_t image_slab_count() const noexcept;
    std::size_t small_image_slab_count() const noexcept;
    std::size_t large_image_slab_count() const noexcept;
    std::size_t committed_slab_bytes() const noexcept { return committed_slab_bytes_; }
    std::size_t committed_slab_cap_bytes() const noexcept {
        return full_ram_mode_ ? kFullCommittedSlabCapBytes : kAppletCommittedSlabCapBytes;
    }
    std::uint64_t image_slab_allocations() const noexcept { return image_slab_allocations_; }
    std::uint64_t small_slab_allocations() const noexcept { return small_slab_allocations_; }
    std::uint64_t large_slab_allocations() const noexcept { return large_slab_allocations_; }
    std::uint64_t frame_upload_count() const noexcept { return frame_upload_count_; }
    std::uint64_t frame_upload_bytes() const noexcept { return frame_upload_bytes_; }
    std::uint64_t last_vsync_wait_us() const noexcept { return last_vsync_wait_us_; }

    // Texture & dynamic offscreen render target lifecycle (Core 0 ownership)
    TextureHandle create_texture(int w, int h, TextureFormat fmt, const void* initial_pixels,
                                 bool dynamic_lru = true, bool allow_direct_upload = false);
    TextureHandle create_render_target(int w, int h, bool dynamic_lru = false);
    void update_texture_subrect_strided(TextureHandle h, int x, int y, int w, int h_px,
                                        const void* src_top_left, std::size_t src_stride_bytes);
    void update_texture_subrect(TextureHandle h, int x, int y, int w, int h_px, const void* pixels);
    void update_texture_full(TextureHandle h, const void* pixels);
    void touch_texture_lru(TextureHandle h) noexcept;
    void destroy_texture(TextureHandle h);
    bool get_texture_size(TextureHandle h, int& out_w, int& out_h) const noexcept;
    [[nodiscard]] bool is_texture_alive(TextureHandle h) const noexcept;
    [[nodiscard]] bool is_texture_gpu_ready(TextureHandle h) const noexcept;
    [[nodiscard]] bool uses_one_gob_tile_fix(TextureHandle h) const noexcept;
    [[nodiscard]] std::size_t texture_storage_bytes(TextureHandle h) const noexcept;

    // Frame recording (Core 0 exclusive)
    bool begin_frame(Color4 clear_col);
    void end_frame();

    // Plain 1:1 unmodified linear presentation of internal scene_cur_ game canvas
    void present_game_canvas_plain(RectF dst_screen_rect);
    // Aspect-fit centred presentation of the active game canvas (bit-exact Nearest 1:1 blit).
    void present_game_canvas_fit();
    // Aspect-fit viewport of the active canvas in physical pixels / 1280x720 logical UI units.
    ViewportRect canvas_viewport_physical() const noexcept;
    RectF canvas_viewport_logical() const noexcept;

    // Offscreen MV game canvas, dynamic render targets & MV sprite/filter shaders
    void begin_game_canvas(float logical_canvas_w, float logical_canvas_h, Color4 clear_col,
                           bool clear = true);
    void end_game_canvas();
    void begin_render_target(TextureHandle rt, float logical_w, float logical_h, Color4 clear_col,
                             bool clear = true);
    void end_render_target();
    void clear_render_target_rect(RectF clip_logical, Color4 clear_col);
    void blit_render_target(TextureHandle src_rt, TextureHandle dst_rt);
    void draw_mv_quad(const MvQuadParams& params);

    // Plain textured/glyph quad (tex == 0u binds white 1x1 texture without counting as missing).
    // `filter` selects sampler Slot 0 (Linear) or Slot 1 (Nearest) for this layer.
    void draw_quad(RectF dst, RectF uv, TextureHandle tex, Color4 color, bool is_r8_glyph = false,
                   SamplerFilter filter = SamplerFilter::Linear);

#ifndef __SWITCH__
    // Host-only helpers to inspect/override descriptor pool capacity and fence readiness in tests.
    void set_host_descriptor_limit_for_test(std::size_t max_dyn_descs);
    void signal_host_fences_for_test() noexcept;
    bool host_is_texture_uploaded(TextureHandle h) const noexcept;
#endif

private:
    static constexpr std::uint32_t kSwapSlots = 3u;
    static constexpr std::uint32_t kFrameSlots = 2u;
    static constexpr std::uint32_t kCmdBytes = 512u * 1024u;
    static constexpr std::uint32_t kCmdOverflowChunkBytes = 256u * 1024u;

    enum ShaderSlot : std::size_t {
        kShSpriteVsh = 0,
        kShSpriteFsh = 1,
        kShMvQuadVsh = 2,
        kShMvQuadFsh = 3,
        kShMvToneFsh = 4,
        kShCount = 5,
    };

    static constexpr std::uint32_t kDescWhite = 0u;
    static constexpr std::uint32_t kDescSceneCur = 1u;

    enum class CmdKind : std::uint8_t {
        MeshBatch = 0,
        BeginSceneCanvas = 1,
        EndSceneCanvas = 2,
        BeginRenderTarget = 3,
        EndRenderTarget = 4,
        BlitRenderTarget = 5,
        MvQuad = 6,
        PresentScenePlain = 7,
        ClearRect = 8,
    };

    struct DrawCmd {
        CmdKind kind = CmdKind::MeshBatch;
        float canvas_logical_w = kCanvasW;
        float canvas_logical_h = kCanvasH;
        Color4 fill_top{};
        RectF clip_rect{};
        TextureHandle tex = 0u;
        TextureHandle tex_secondary = 0u;
        bool is_r8_glyph = false;
        bool clear_target = true;
        SamplerFilter filter = SamplerFilter::Linear;
        std::uint32_t idx_offset = 0u;
        std::uint32_t idx_count = 0u;
        std::uint32_t mv_idx = 0u;
    };

    struct PendingSubUpload {
        TextureHandle handle = 0u;
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        int uploaded_rows = 0;
        std::uint32_t bpp = 4u;
        bool zero_fill = false;
        std::vector<std::uint8_t> bytes;
    };

    struct SlabFreeRange {
        std::uint32_t offset = 0u;
        std::uint32_t size = 0u;
    };

    enum class SlabTier : std::uint8_t {
        Small = 0,
        Large = 1,
    };

    struct ImageSlab {
        SlabTier tier = SlabTier::Large;
        std::uint32_t size = 0u;
        std::vector<SlabFreeRange> free_ranges;
#ifdef __SWITCH__
        DkMemBlock mem = nullptr;
        void* backing = nullptr;
#endif
    };

    struct GpuTex {
        int w = 0;
        int h = 0;
        TextureFormat fmt = TextureFormat::RGBA8;
        std::uint32_t desc_id = 0u;
        std::uint32_t storage_bytes = 0u;
        int slab_index = -1;
        std::uint32_t slab_offset = 0u;
        std::uint32_t slab_alloc_size = 0u;
        bool dynamic_lru = true;
        bool is_render_target = false;
        bool one_gob_tile = false;
        bool pending_destroy = false;
        bool host_uploaded = false;
        bool gpu_ready = false;
        std::uint64_t last_use_stamp = 0u;
        std::uint64_t last_gpu_ref_frame = 0u;
        std::uint64_t last_copy_frame = 0u;
#ifdef __SWITCH__
        DkMemBlock mem = nullptr;
        void* backing = nullptr;
        DkImage image{};
#endif
    };

    struct RetiredResource {
        std::uint32_t desc_id = 0u;
        int slab_index = -1;
        std::uint32_t slab_offset = 0u;
        std::uint32_t slab_alloc_size = 0u;
#ifdef __SWITCH__
        DkMemBlock mem = nullptr;
        void* backing = nullptr;
#endif
    };

#ifdef __SWITCH__
    struct CmdOverflowChunk {
        DkMemBlock mem = nullptr;
        void* backing = nullptr;
    };

    struct OffscreenTarget {
        DkMemBlock mem = nullptr;
        void* backing = nullptr;
        DkImage image{};
        std::uint32_t w = 0u;
        std::uint32_t h = 0u;
        std::uint32_t desc_id = 0u;
    };
#endif

    struct FrameSlot {
        Deko3dBackend* owner = nullptr;
        std::uint32_t dyn_cursor = 0u;
        bool fence_armed = false;
#ifndef __SWITCH__
        bool host_fence_signaled = false;
#endif
        std::vector<TextureHandle> deferred_destroy_handles;
        std::vector<RetiredResource> retired;
#ifdef __SWITCH__
        DkMemBlock cmd_mem = nullptr;
        void* cmd_backing = nullptr;
        DkCmdBuf cmd = nullptr;
        std::vector<CmdOverflowChunk> cmd_overflow;
        DkMemBlock dyn_mem = nullptr;
        void* dyn_backing = nullptr;
        std::uint8_t* dyn_cpu = nullptr;
        DkGpuAddr dyn_gpu = 0u;
        DkFence fence{};
#endif
    };

    void evict_lru_if_needed(std::size_t incoming_bytes);
    void pre_evict_descriptor_headroom();
    bool ensure_descriptor_available();
    bool reclaim_retired_slots(bool blocking);
    bool reclaim_unreferenced_deferred_in_frame();
    bool has_other_armed_fence() const noexcept;
    bool evict_one_lru_victim(bool immediate_if_idle);
    void release_texture_resources_now(GpuTex& t) noexcept;
    void finalize_deferred_destroys(FrameSlot& slot);
    void retire_texture_entry(GpuTex&& t);
    void drain_retired(FrameSlot& slot);
    std::size_t count_pending_reclaim_descs() const noexcept;
    bool record_pending_uploads(FrameSlot& slot, bool mid_frame_pass);
    void execute_draw_list(FrameSlot& slot);
    static bool is_slab_empty(const ImageSlab& slab) noexcept;
    void release_slab(ImageSlab& slab) noexcept;
    bool alloc_image_slab(std::uint32_t bytes, std::uint32_t alignment,
                          int& out_slab_index, std::uint32_t& out_offset,
                          std::uint32_t& out_alloc_size);
    void free_image_slab(int slab_index, std::uint32_t offset, std::uint32_t size) noexcept;
    void destroy_all_image_slabs() noexcept;

#ifdef __SWITCH__
    void execute_mv_quad_cmd(FrameSlot& slot, const DrawCmd& dc, const MvQuadParams& mq,
                             DkGpuAddr vtx_gpu, std::uint32_t vtx_bytes, DkGpuAddr idx_gpu,
                             float cur_log_w, float cur_log_h, std::uint32_t cur_rt_w,
                             std::uint32_t cur_rt_h, int& active_pipe,
                             DkGpuAddr& mv_vubo_gpu, float& mv_vubo_lw, float& mv_vubo_lh);
    static void dk_debug_cb(void* user, const char* ctx, DkResult res, const char* msg);
    static void cmdbuf_add_mem_cb(void* user, DkCmdBuf cmdbuf, std::size_t min_req_size) noexcept;
    static void release_cmd_overflow(FrameSlot& slot) noexcept;
    DkMemBlock alloc_aligned_block(std::uint32_t bytes, std::uint32_t flags, void*& out_backing);
    static void free_aligned_block(DkMemBlock& blk, void*& backing) noexcept;
    bool alloc_offscreen(OffscreenTarget& dst, std::uint32_t w, std::uint32_t h, std::uint32_t desc_id);
    void write_image_descriptor(std::uint32_t desc_id, const DkImage& img, TextureFormat fmt);
    DkGpuAddr push_dyn_data(FrameSlot& slot, const void* data, std::uint32_t size,
                            std::uint32_t align, bool zero_fill = false);
#endif

    bool initialized_ = false;
    bool full_ram_mode_ = true;
    bool failed_ = false;
    bool in_frame_ = false;
    bool descriptors_dirty_ = false;
    bool uploads_need_barrier_ = false;
    std::uint32_t render_w_ = 1280u;
    std::uint32_t render_h_ = 720u;
    std::uint32_t dyn_capacity_ = kFullDynBytes;
    std::uint32_t cur_slot_ = 0u;
    int acquired_img_ = -1;

    std::uint32_t active_scene_phys_w_ = 1280u;
    std::uint32_t active_scene_phys_h_ = 720u;
    float active_scene_log_w_ = kCanvasW;
    float active_scene_log_h_ = kCanvasH;

    TextureHandle next_handle_ = 1u;
    std::uint64_t lru_clock_ = 1u;
    std::uint64_t frame_start_stamp_ = 1u;
    std::uint64_t frame_index_ = 0u;
    std::size_t vram_cap_bytes_ = kFullDynamicVramCapBytes;
    std::size_t dynamic_vram_bytes_ = 0u;
    std::size_t pending_destroy_dynamic_vram_bytes_ = 0u;
    std::size_t committed_slab_bytes_ = 0u;
    std::size_t max_dyn_descs_ = kMaxDescs - kDynDescBase;

    std::uint64_t total_uploaded_chunks_ = 0u;
    std::uint64_t total_uploaded_bytes_ = 0u;
    std::uint64_t total_lru_evictions_ = 0u;
    std::uint64_t missing_texture_draw_count_ = 0u;
    std::uint64_t mid_frame_flushed_uploads_ = 0u;
    std::uint32_t max_upload_chunk_rows_ = 0u;
    std::uint64_t sampler_draws_[kSamplerSlotCount]{};
    std::uint64_t mv_blend_draws_[4]{};
    std::uint64_t mv_tone_draws_ = 0u;
    std::uint64_t mv_clipped_draws_ = 0u;
    std::uint64_t mv_clear_rect_draws_ = 0u;
    std::uint64_t mv_premul_draws_ = 0u;
    std::uint64_t rt_noclear_rebinds_ = 0u;
    std::uint64_t mv_batched_quad_merges_ = 0u;
    std::uint64_t skipped_unready_draws_ = 0u;
    std::uint64_t direct_subrect_uploads_ = 0u;
    std::uint64_t direct_create_uploads_ = 0u;
    std::uint64_t coalesced_upload_barriers_ = 0u;
    std::uint64_t same_frame_copy_barriers_ = 0u;
    std::uint64_t image_slab_allocations_ = 0u;
    std::uint64_t small_slab_allocations_ = 0u;
    std::uint64_t large_slab_allocations_ = 0u;
    std::uint64_t frame_upload_count_ = 0u;
    std::uint64_t frame_upload_bytes_ = 0u;
    std::uint64_t last_vsync_wait_us_ = 0u;

    FrameSlot slots_[kFrameSlots]{};
    std::vector<ImageSlab> image_slabs_;
    std::vector<std::uint32_t> free_descs_;
    std::unordered_map<TextureHandle, GpuTex> textures_;
    std::deque<PendingSubUpload> pending_uploads_;

    std::vector<Vertex2D> vertices_;
    std::vector<std::uint32_t> indices_;
    std::vector<DrawCmd> draw_cmds_;
    std::vector<MvQuadParams> mv_quads_;

#ifdef __SWITCH__
    DkDevice device_ = nullptr;
    DkQueue queue_ = nullptr;
    DkSwapchain swapchain_ = nullptr;
    DkMemBlock swap_mem_ = nullptr;
    void* swap_backing_ = nullptr;
    DkImage swap_images_[kSwapSlots]{};

    DkMemBlock desc_mem_ = nullptr;
    void* desc_backing_ = nullptr;
    DkImageDescriptor* img_descs_ = nullptr;
    DkMemBlock samp_mem_ = nullptr;
    void* samp_backing_ = nullptr;

    DkMemBlock code_mem_ = nullptr;
    void* code_backing_ = nullptr;
    DkShader shaders_[kShCount]{};

    OffscreenTarget scene_cur_{};
    GpuTex white_tex_{};
#endif
};

} // namespace winter::rhi
