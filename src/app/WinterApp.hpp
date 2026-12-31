#pragma once

#include "app/MvAudrenSink.hpp"
#include "app/MvDeko3dRenderer.hpp"
#include "app/SwitchGamepadOverlay.hpp"
#include "app/SwitchInputFusion.hpp"
#include "app/SwitchUiSkin.hpp"
#include "audio/AudrenMixer.hpp"
#include "mv/MvInputFormBridge.hpp"
#include "mv/MvRuntime.hpp"
#include "mv/MvSaveStore.hpp"
#include "platform/AppletLifecycle.hpp"
#include "platform/SharedFontService.hpp"
#include "rhi/Deko3dBackend.hpp"
#include "rhi/FontAtlas.hpp"
#include "ui/Theme.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace winter::app {

struct WinterAppOptions {
    std::string data_dir_override;
    std::string override_dir_override; // Optional `switch_overrides/` priority overlay dir
    std::string save_dir_override;
    std::string shader_dir_override;
    std::string error_log_override;
    std::uint64_t initial_epoch_ms = 0u; // 0 = seed from OS wall clock (fallback 2026-01-01 if < 1700000000000)
    bool enable_usb_telemetry = true;  // Tuning default ON (read-only ONX1; UsbTelemetry ctor stays OFF)
    int max_frames = 0;                // >0 exits cleanly after N frames (host tests)
};

// Direct-boot pure native Nintendo Switch application for 《冬日狂想曲》.
// All heavy subcomponents are heap-allocated so every function stays well under the 4 KiB stack cap.
class WinterApp {
public:
    static constexpr std::uint64_t kTitleId = 0x01009D6A00000000ULL;
    static constexpr float kMaxContinuousBoostSec = 10.0f;
    static constexpr float kBoostCooldownSec = 3.0f;
    static constexpr int kPostLoadHoldoverFrames = 4;
    static constexpr std::uint64_t kSpikeBoostArmUs = 20'000ULL;
    static constexpr std::uint64_t kSpikeBoostCalmUs = 12'000ULL;
    static constexpr int kSpikeBoostHoldFrames = 8;
    static constexpr int kSpikeBoostCalmReleaseFrames = 2;
    static constexpr std::size_t kMaxTelemetryLineBytes = 215u;
    static constexpr std::uint64_t kFallbackEpochMs = 1767225600000ULL;
    static constexpr std::int64_t kMinValidOsEpochMs = 1700000000000LL;

    [[nodiscard]] static constexpr std::uint64_t resolve_initial_epoch_ms(
        std::uint64_t override_ms, std::int64_t os_clock_ms) noexcept {
        if (override_ms != 0u) return override_ms;
        if (os_clock_ms >= kMinValidOsEpochMs) {
            return static_cast<std::uint64_t>(os_clock_ms);
        }
        return kFallbackEpochMs;
    }

    struct PerfLogFields {
        int map_id = 0;
        const char* scene = "Map000";
        double fps = 60.0;
        double avg_cpu_ms = 0.0;
        double p95_cpu_ms = 0.0;
        double max_cpu_ms = 0.0;
        std::uint64_t ui_us = 0u;
        std::uint64_t js_us = 0u;
        std::uint64_t ext_us = 0u;
        std::uint64_t beg_us = 0u;
        std::uint64_t vsync_us = 0u;
        std::uint64_t ren_us = 0u;
        std::uint64_t end_us = 0u;
        std::size_t cmd_count = 0u;
        std::uint64_t merges = 0u;
        std::uint64_t layers = 0u;
        bool held_frame = false;
        std::uint64_t uploads = 0u;
        std::uint64_t subrect_uploads = 0u;
        std::uint64_t upload_kib = 0u;
        std::uint64_t skipped_unready_draws = 0u;
        std::uint32_t sdec_count = 0u;
        std::uint64_t sdec_us = 0u;
        std::uint32_t gc_count = 0u;
        std::uint64_t gc_us = 0u;
        int active_event_id = 0;
        int active_common_event_id = 0;
        std::uint8_t interp_depth = 0u;
        char fade_flag = '-';
        std::size_t core1_pending = 0u;
        std::uint64_t core1_dedup_hits = 0u;
        std::size_t core1_mib = 0u;
        std::size_t vram_mib = 0u;
        char boost_reason = '0';
    };

    struct SpikeLogFields {
        std::uint64_t frame = 0u;
        int map_id = 0;
        double dt_ms = 0.0;
        double cpu_ms = 0.0;
        std::uint64_t ui_us = 0u;
        std::uint64_t js_us = 0u;
        std::uint64_t ext_us = 0u;
        std::uint64_t beg_us = 0u;
        std::uint64_t vsync_us = 0u;
        std::uint64_t ren_us = 0u;
        std::uint64_t end_us = 0u;
        std::uint64_t upload_kib = 0u;
        std::uint64_t skipped_unready_draws = 0u;
        std::uint32_t sdec_count = 0u;
        std::uint64_t sdec_us = 0u;
        std::string_view sync_url{};
        std::uint32_t gc_count = 0u;
        std::uint64_t gc_us = 0u;
        int active_event_id = 0;
        int active_common_event_id = 0;
        std::uint8_t interp_depth = 0u;
        char fade_flag = '-';
        char boost_reason = '0';
    };

    // Zero-alloc URL shortener for [SPIKE]: basename after last '/', "data:img" for data: URLs,
    // "-" if empty, capped to max 32 UTF-8-safe bytes.
    static const char* short_sync_url(std::string_view url, char* out, std::size_t out_cap) noexcept;
    [[nodiscard]] static constexpr char fade_flag_char(std::uint8_t screen_brightness,
                                                       bool is_screen_fading) noexcept {
        if (screen_brightness == 0u) return 'b';
        if (is_screen_fading || screen_brightness < 245u) return 'f';
        return '-';
    }
    static std::size_t format_perf_log(char* out, std::size_t out_cap,
                                       const PerfLogFields& f) noexcept;
    static std::size_t format_spike_log(char* out, std::size_t out_cap,
                                        const SpikeLogFields& f) noexcept;

    WinterApp();
    ~WinterApp();

    WinterApp(const WinterApp&) = delete;
    WinterApp& operator=(const WinterApp&) = delete;

    // Runs the full Switch / host direct-boot loop until exit request (`+` on missing-data screen,
    // HOME exit, or `opts.max_frames`).
    int run(const WinterAppOptions& opts = {});

    // Deterministic step-by-step lifecycle API for host integration & 2,500-frame soak testing.
    bool init(const WinterAppOptions& opts, std::string& err);
    bool tick_once(float dt_sec, const platform::InputFrame& input);
    void shutdown();

    [[nodiscard]] bool is_initialized() const noexcept { return initialized_; }
    [[nodiscard]] bool has_game_data() const noexcept { return has_game_data_; }
    [[nodiscard]] std::uint64_t rendered_frames() const noexcept { return rendered_frames_; }
    [[nodiscard]] std::uint64_t ui_state_query_count() const noexcept {
        return ui_state_query_count_;
    }
    [[nodiscard]] static constexpr rhi::ViewportRect touch_viewport_logical() noexcept {
        return rhi::compute_aspect_fit_viewport(1280, 720,
                                                static_cast<float>(mv::kMvLogicalW),
                                                static_cast<float>(mv::kMvLogicalH));
    }
    [[nodiscard]] std::size_t last_shutdown_live_textures() const noexcept {
        return last_shutdown_live_textures_;
    }
    [[nodiscard]] std::size_t last_shutdown_save_commit_count() const noexcept {
        return last_shutdown_save_commit_count_;
    }
    [[nodiscard]] bool last_extract_allowed_gpu_hold() const noexcept {
        return last_extract_allowed_gpu_hold_;
    }
    [[nodiscard]] const std::string& mounted_data_dir() const noexcept { return mounted_data_dir_; }
    [[nodiscard]] const std::string& active_save_dir() const noexcept { return active_save_dir_; }

    [[nodiscard]] rhi::Deko3dBackend& rhi() noexcept { return *rhi_; }
    [[nodiscard]] const rhi::Deko3dBackend& rhi() const noexcept { return *rhi_; }
    [[nodiscard]] const MvDeko3dRenderer& mv_renderer() const noexcept { return *mv_renderer_; }
    [[nodiscard]] const MvAudrenSink& audio_sink() const noexcept { return *audio_sink_; }
    [[nodiscard]] mv::MvRuntime& runtime() noexcept { return *runtime_; }
    [[nodiscard]] const mv::MvRuntime& runtime() const noexcept { return *runtime_; }
    [[nodiscard]] const mv::MvSaveStore* save_store() const noexcept { return save_store_.get(); }
    [[nodiscard]] const vfs::RpgmvVfs* vfs() const noexcept { return vfs_.get(); }
    [[nodiscard]] platform::AppletLifecycle& lifecycle() noexcept { return *lifecycle_; }
    [[nodiscard]] const SwitchInputFusion& input_fusion() const noexcept { return input_fusion_; }
    [[nodiscard]] const SwitchGamepadOverlay& overlay() const noexcept { return overlay_; }
    [[nodiscard]] char active_boost_reason() const noexcept { return active_boost_reason_; }
    [[nodiscard]] char last_step_scope_boost_reason() const noexcept {
        return step_scope_boost_reason_;
    }
    [[nodiscard]] float cpu_boost_cooldown_sec() const noexcept { return cpu_boost_cooldown_sec_; }
    [[nodiscard]] int post_load_boost_frames() const noexcept { return post_load_boost_frames_; }
    [[nodiscard]] int spike_boost_hold_frames() const noexcept { return spike_boost_hold_frames_; }

#ifndef __SWITCH__
    // Deterministic host test hooks (zero overhead / absent on Switch).
    void advance_host_wall_clock_for_test(float sec) noexcept {
        if (sec > 0.0f) {
            host_wall_clock_offset_us_ += static_cast<std::uint64_t>(sec * 1'000'000.0);
        }
    }
    void set_host_forced_frame_cpu_us_for_test(std::uint64_t cpu_us) noexcept {
        host_forced_frame_cpu_us_ = cpu_us;
    }
#endif

private:
    struct FramePerfSample {
        std::uint64_t ui_us = 0u;
        std::uint64_t js_us = 0u;
        std::uint64_t ext_us = 0u;
        std::uint64_t beg_us = 0u;
        std::uint64_t vsync_us = 0u;
        std::uint64_t ren_us = 0u;
        std::uint64_t end_us = 0u;
        std::uint64_t total_cpu_us = 0u;
        std::size_t cmd_count = 0u;
        std::uint64_t merges = 0u;
        std::uint64_t layers = 0u;
        std::uint64_t uploads = 0u;
        std::uint64_t subrect_uploads = 0u;
        std::uint64_t upload_kib = 0u;
        std::uint64_t skipped_unready_draws = 0u;
        bool held_frame = false;
    };

    bool probe_and_mount_vfs(const WinterAppOptions& opts, std::string& out_err);
    void init_save_store(const WinterAppOptions& opts);
    InputFusionContext query_input_context();
    void flush_focus_loss_inputs();
    void reset_perf_window() noexcept;
    [[nodiscard]] std::uint64_t current_wall_us() const noexcept;
    [[nodiscard]] char compute_desired_boost_reason() const noexcept;
    void apply_cpu_boost_state() noexcept;
    void reset_transient_boost_on_focus_loss() noexcept;
    void on_boost_scope(bool enabled, char reason) noexcept;
    static void boost_scope_trampoline(void* ctx, bool enabled, char reason) noexcept;
    void update_post_step_boost(float dt_sec) noexcept;
    void update_adaptive_spike_boost(std::uint64_t total_cpu_us) noexcept;
    void update_telemetry(float dt_sec, const FramePerfSample* perf = nullptr,
                          char spike_boost_reason = '0');
    void write_fatal_log(const std::string& reason) const;

    ui::ThemePalette pal_ = ui::ThemePalette::dark();
    std::unique_ptr<platform::AppletLifecycle> lifecycle_;
    std::unique_ptr<platform::SharedFontService> fonts_;
    std::unique_ptr<rhi::Deko3dBackend> rhi_;
    std::unique_ptr<rhi::FontAtlas> font_atlas_;
    std::unique_ptr<audio::AudrenMixer> mixer_;
    std::unique_ptr<vfs::RpgmvVfs> vfs_;
    std::unique_ptr<mv::MvSaveStore> save_store_;
    std::unique_ptr<mv::IMvSaveBackend> boosted_save_backend_;
    std::unique_ptr<mv::SwkbdInputFormProvider> input_form_;
    std::unique_ptr<MvDeko3dRenderer> mv_renderer_;
    std::unique_ptr<MvAudrenSink> audio_sink_;
    std::unique_ptr<mv::MvRuntime> runtime_;
    SwitchInputFusion input_fusion_;
    SwitchGamepadOverlay overlay_;

    mv::MvRenderFrame render_frame_;
    mv::MvUiInputState ui_input_state_;
    std::vector<mv::MvInputEvent> frame_events_;

    std::string mounted_data_dir_;
    std::string active_save_dir_;
    std::string error_log_path_;
    bool initialized_ = false;
    bool has_game_data_ = false;
    bool rhi_ok_ = false;
    bool font_ok_ = false;
    bool mixer_ok_ = false;
    bool usb_enabled_ = false;
    bool boot_boost_active_ = false;
    bool prev_loading_transition_ = false;
    int post_load_boost_frames_ = 0;
    int save_scope_depth_ = 0;
    int gc_scope_depth_ = 0;
    int spike_boost_hold_frames_ = 0;
    int spike_calm_streak_ = 0;
    char active_boost_reason_ = '0';
    char step_scope_boost_reason_ = '0';
    float cpu_boost_elapsed_sec_ = 0.0f;
    float cpu_boost_cooldown_sec_ = 0.0f;
    std::uint64_t boost_last_wall_us_ = 0u;
    bool prev_focused_ = true;
    std::uint64_t prev_resume_gen_ = 0u;
    bool force_fresh_submit_ = false;
    bool last_extract_allowed_gpu_hold_ = true;
    bool ui_state_valid_ = false;
    int ui_state_map_id_ = -1;
    std::string ui_state_scene_name_;
    std::uint64_t ui_state_query_count_ = 0u;
    double step_accum_sec_ = 0.0;
    std::uint64_t rendered_frames_ = 0u;
    std::size_t last_shutdown_live_textures_ = 0u;
    std::size_t last_shutdown_save_commit_count_ = 0u;
    double fps_ema_ = 60.0;
    float frame_ms_max_ = 0.0f;

    // 60-frame rolling CPU telemetry ring (lives on heap inside WinterApp)
    std::array<std::uint32_t, 60> cpu_ring_us_{};
    std::array<std::uint32_t, 60> cpu_sort_us_{};
    std::size_t cpu_ring_head_ = 0u;
    std::size_t cpu_ring_count_ = 0u;
    std::uint64_t perf_win_frames_ = 0u;
    std::uint64_t perf_sum_ui_us_ = 0u;
    std::uint64_t perf_sum_js_us_ = 0u;
    std::uint64_t perf_sum_ext_us_ = 0u;
    std::uint64_t perf_sum_beg_us_ = 0u;
    std::uint64_t perf_sum_vsync_us_ = 0u;
    std::uint64_t perf_sum_ren_us_ = 0u;
    std::uint64_t perf_sum_end_us_ = 0u;
    std::uint64_t perf_sum_uploads_ = 0u;
    std::uint64_t perf_sum_subrects_ = 0u;
    std::uint64_t perf_sum_upload_kib_ = 0u;
    std::uint64_t perf_sum_unready_ = 0u;
    std::uint64_t perf_sum_sdec_cnt_ = 0u;
    std::uint64_t perf_sum_sdec_us_ = 0u;
    std::uint64_t perf_sum_gc_cnt_ = 0u;
    std::uint64_t perf_sum_gc_us_ = 0u;
    std::uint64_t perf_last_emit_us_ = 0u;

#ifndef __SWITCH__
    std::uint64_t host_wall_clock_offset_us_ = 0u;
    std::uint64_t host_forced_frame_cpu_us_ = 0u;
#endif

#ifdef __SWITCH__
    bool romfs_mounted_ = false;
    bool save_mounted_ = false;
#endif
};

} // namespace winter::app
