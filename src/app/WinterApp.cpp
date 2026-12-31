#include "app/WinterApp.hpp"

#include "core/AtomicFile.hpp"
#include "core/Log.hpp"
#ifdef WINTER_SD_LOG
#include "core/SdLog.hpp"
#endif
#include "core/UsbTelemetry.hpp"
#include "ui/UiKit.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string_view>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace winter::app {

namespace fs = std::filesystem;

namespace {

constexpr double kFixedStepSec = 1.0 / 60.0;
constexpr int kMaxSubstepsPerFrame = 1; // At most 1 sim step per rendered frame (prevents catch-up spiral)

inline std::uint64_t monotonic_us() noexcept {
#ifdef __SWITCH__
    return ::armTicksToNs(::armGetSystemTick()) / 1000ULL;
#else
    using Clock = std::chrono::steady_clock;
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now().time_since_epoch())
            .count());
#endif
}

bool dir_has_mv_system_json(const std::string& dir) noexcept {
    if (dir.empty()) return false;
    std::error_code ec;
    const fs::path p = fs::path(dir) / "data" / "System.json";
    return fs::is_regular_file(p, ec) && !ec;
}

class BoostedSaveBackend final : public mv::IMvSaveBackend {
public:
    using ScopeFn = void (*)(void*, bool, char) noexcept;

    BoostedSaveBackend(mv::IMvSaveBackend* inner, ScopeFn scope_fn, void* scope_ctx) noexcept
        : inner_(inner), scope_fn_(scope_fn), scope_ctx_(scope_ctx) {}

    bool save_item(std::string_view key, std::string_view value, std::string& err) override {
        if (!inner_) {
            err = "BoostedSaveBackend: null inner backend";
            return false;
        }
        ScopedBoost boost(scope_fn_, scope_ctx_);
        return inner_->save_item(key, value, err);
    }

    bool load_item(std::string_view key, std::string& out_value) const override {
        if (!inner_) return false;
        ScopedBoost boost(scope_fn_, scope_ctx_);
        return inner_->load_item(key, out_value);
    }

    bool has_item(std::string_view key) const override {
        return inner_ ? inner_->has_item(key) : false;
    }

    bool remove_item(std::string_view key) override {
        return inner_ ? inner_->remove_item(key) : false;
    }

private:
    struct ScopedBoost {
        ScopeFn fn = nullptr;
        void* ctx = nullptr;

        ScopedBoost(ScopeFn f, void* c) noexcept : fn(f), ctx(c) {
            if (fn) fn(ctx, true, 'S');
        }
        ~ScopedBoost() {
            if (fn) fn(ctx, false, 'S');
        }
        ScopedBoost(const ScopedBoost&) = delete;
        ScopedBoost& operator=(const ScopedBoost&) = delete;
    };

    mv::IMvSaveBackend* inner_ = nullptr;
    ScopeFn scope_fn_ = nullptr;
    void* scope_ctx_ = nullptr;
};

} // namespace

const char* WinterApp::short_sync_url(std::string_view url, char* out,
                                      std::size_t out_cap) noexcept {
    if (!out || out_cap == 0u) return "";
    std::string_view base;
    if (url.empty()) {
        base = "-";
    } else if (url.starts_with("data:")) {
        base = "data:img";
    } else {
        const std::size_t slash = url.find_last_of("/\\");
        base = (slash != std::string_view::npos) ? url.substr(slash + 1u) : url;
        if (base.empty()) base = "-";
    }
    const std::size_t max_len = std::min<std::size_t>(32u, out_cap - 1u);
    std::size_t n = std::min(base.size(), max_len);
    if (n < base.size()) {
        while (n > 0u && (static_cast<unsigned char>(base[n]) & 0xC0u) == 0x80u) {
            --n;
        }
    }
    if (n > 0u) {
        std::memcpy(out, base.data(), n);
    }
    out[n] = '\0';
    return out;
}

std::size_t WinterApp::format_perf_log(char* out, std::size_t out_cap,
                                       const PerfLogFields& f) noexcept {
    if (!out || out_cap == 0u) return 0u;
    const char* sc = (f.scene && f.scene[0] != '\0') ? f.scene : "-";
    const char fade = (f.fade_flag != '\0') ? f.fade_flag : '-';
    const char bst = (f.boost_reason != '\0') ? f.boost_reason : '0';
    const int n = std::snprintf(
        out, out_cap,
        "m=%d/%.8s fps=%.1f cpu=%.1f/%.1f/%.1f "
        "u=%llu j=%llu x=%llu b=%llu vsync=%llu r=%llu e=%llu "
        "c=%zu/%llu/%llu/%u up=%llu/%llu/%lluK ur=%llu sd=%u/%lluu "
        "gc=%u/%lluu ev=%d/%dd%u%c c1=%zu/%llu/%zuM v=%zuM bst=%c",
        f.map_id,
        sc,
        f.fps,
        f.avg_cpu_ms,
        f.p95_cpu_ms,
        f.max_cpu_ms,
        static_cast<unsigned long long>(f.ui_us),
        static_cast<unsigned long long>(f.js_us),
        static_cast<unsigned long long>(f.ext_us),
        static_cast<unsigned long long>(f.beg_us),
        static_cast<unsigned long long>(f.vsync_us),
        static_cast<unsigned long long>(f.ren_us),
        static_cast<unsigned long long>(f.end_us),
        f.cmd_count,
        static_cast<unsigned long long>(f.merges),
        static_cast<unsigned long long>(f.layers),
        f.held_frame ? 1u : 0u,
        static_cast<unsigned long long>(f.uploads),
        static_cast<unsigned long long>(f.subrect_uploads),
        static_cast<unsigned long long>(f.upload_kib),
        static_cast<unsigned long long>(f.skipped_unready_draws),
        static_cast<unsigned>(f.sdec_count),
        static_cast<unsigned long long>(f.sdec_us),
        static_cast<unsigned>(f.gc_count),
        static_cast<unsigned long long>(f.gc_us),
        f.active_event_id,
        f.active_common_event_id,
        static_cast<unsigned>(f.interp_depth),
        fade,
        f.core1_pending,
        static_cast<unsigned long long>(f.core1_dedup_hits),
        f.core1_mib,
        f.vram_mib,
        bst);
    if (n <= 0) {
        out[0] = '\0';
        return 0u;
    }
    return std::min<std::size_t>(static_cast<std::size_t>(n), out_cap - 1u);
}

std::size_t WinterApp::format_spike_log(char* out, std::size_t out_cap,
                                        const SpikeLogFields& f) noexcept {
    if (!out || out_cap == 0u) return 0u;
    char sync_short[33]{};
    short_sync_url(f.sync_url, sync_short, sizeof(sync_short));
    const char fade = (f.fade_flag != '\0') ? f.fade_flag : '-';
    const char bst = (f.boost_reason != '\0') ? f.boost_reason : '0';
    const int n = std::snprintf(
        out, out_cap,
        "f=%llu m=%d dt=%.1f cpu=%.2f "
        "[u=%llu j=%llu x=%llu b=%llu vsync=%llu r=%llu e=%llu] "
        "up=%lluK ur=%llu sd=%u(%lluu,%.32s) gc=%u(%lluu) ev=%d/%dd%u%c bst=%c",
        static_cast<unsigned long long>(f.frame),
        f.map_id,
        f.dt_ms,
        f.cpu_ms,
        static_cast<unsigned long long>(f.ui_us),
        static_cast<unsigned long long>(f.js_us),
        static_cast<unsigned long long>(f.ext_us),
        static_cast<unsigned long long>(f.beg_us),
        static_cast<unsigned long long>(f.vsync_us),
        static_cast<unsigned long long>(f.ren_us),
        static_cast<unsigned long long>(f.end_us),
        static_cast<unsigned long long>(f.upload_kib),
        static_cast<unsigned long long>(f.skipped_unready_draws),
        static_cast<unsigned>(f.sdec_count),
        static_cast<unsigned long long>(f.sdec_us),
        sync_short,
        static_cast<unsigned>(f.gc_count),
        static_cast<unsigned long long>(f.gc_us),
        f.active_event_id,
        f.active_common_event_id,
        static_cast<unsigned>(f.interp_depth),
        fade,
        bst);
    if (n <= 0) {
        out[0] = '\0';
        return 0u;
    }
    return std::min<std::size_t>(static_cast<std::size_t>(n), out_cap - 1u);
}

WinterApp::WinterApp() = default;
WinterApp::~WinterApp() { shutdown(); }

bool WinterApp::probe_and_mount_vfs(const WinterAppOptions& opts, std::string& out_err) {
    out_err.clear();
    std::vector<std::string> candidates;
    if (!opts.data_dir_override.empty()) {
        candidates.push_back(opts.data_dir_override);
    } else {
#ifdef __SWITCH__
        candidates.emplace_back("romfs:/data");
        candidates.emplace_back("romfs:/www");
        candidates.emplace_back("romfs:/");
        candidates.emplace_back("sdmc:/switch/WinterMemories/data");
        candidates.emplace_back("sdmc:/switch/WinterMemories/www");
#endif
    }

    std::string attempted;
    for (const std::string& dir : candidates) {
        if (!attempted.empty()) attempted += ", ";
        attempted += dir;
        if (!dir_has_mv_system_json(dir)) continue;
        auto candidate_vfs = std::make_unique<vfs::RpgmvVfs>();
        std::string mount_err;
        if (candidate_vfs->mount(dir, mount_err)) {
            // Optional local Switch overrides directory (UI/tutorial overrides; never alters story)
            if (!opts.override_dir_override.empty()) {
                (void)candidate_vfs->apply_override_directory(opts.override_dir_override);
            } else {
#ifdef __SWITCH__
                (void)candidate_vfs->apply_override_directory("sdmc:/switch/WinterMemories/switch_overrides");
#endif
            }
            (void)candidate_vfs->preload_data_files();
            vfs_ = std::move(candidate_vfs);
            mounted_data_dir_ = dir;
            return true;
        }
        out_err = "VFS mount failed at " + dir + ": " + mount_err;
        winter::log_warn("WinterApp", "%s", out_err.c_str());
    }
    if (out_err.empty()) {
        out_err = "VFS probe failed: data/System.json not found";
#ifdef __SWITCH__
        out_err += romfs_mounted_ ? " (romfs_mounted=1" : " (romfs_mounted=0";
        out_err += "; probed: " + attempted + ")";
#else
        if (!attempted.empty()) {
            out_err += " (probed: " + attempted + ")";
        }
#endif
    }
    return false;
}

void WinterApp::init_save_store(const WinterAppOptions& opts) {
    if (!opts.save_dir_override.empty()) {
        active_save_dir_ = opts.save_dir_override;
    } else {
#ifdef __SWITCH__
        AccountUid uid{};
        bool have_uid = false;
        if (R_SUCCEEDED(accountInitialize(AccountServiceType_Application))) {
            if (R_SUCCEEDED(accountGetPreselectedUser(&uid)) && accountUidIsValid(&uid)) {
                have_uid = true;
            } else if (R_SUCCEEDED(accountGetLastOpenedUser(&uid)) && accountUidIsValid(&uid)) {
                have_uid = true;
            }
            accountExit();
        }
        if (have_uid && R_SUCCEEDED(fsdevMountSaveData("save", kTitleId, uid))) {
            save_mounted_ = true;
            active_save_dir_ = "save:/";
        } else {
            active_save_dir_ = "sdmc:/switch/WinterMemories/save";
        }
#else
        active_save_dir_ = "build/host_save";
#endif
    }
    save_store_ = std::make_unique<mv::MvSaveStore>(active_save_dir_);
    boosted_save_backend_ = std::make_unique<BoostedSaveBackend>(
        save_store_.get(), &WinterApp::boost_scope_trampoline, this);
}

void WinterApp::write_fatal_log(const std::string& reason) const {
#ifdef WINTER_SD_LOG
    if (sdlog::active()) {
        log_error("Fatal", "%s", reason.c_str());
        sdlog::flush(true);
    }
#endif
    if (error_log_path_.empty() || reason.empty()) return;
    std::string payload = "WinterMemories fatal error:\n";
    payload += reason;
    payload += "\n";
    (void)winter::write_text_atomic(error_log_path_, payload);
}

void WinterApp::reset_perf_window() noexcept {
    cpu_ring_us_.fill(0u);
    cpu_sort_us_.fill(0u);
    cpu_ring_head_ = 0u;
    cpu_ring_count_ = 0u;
    perf_win_frames_ = 0u;
    perf_sum_ui_us_ = 0u;
    perf_sum_js_us_ = 0u;
    perf_sum_ext_us_ = 0u;
    perf_sum_beg_us_ = 0u;
    perf_sum_vsync_us_ = 0u;
    perf_sum_ren_us_ = 0u;
    perf_sum_end_us_ = 0u;
    perf_sum_uploads_ = 0u;
    perf_sum_subrects_ = 0u;
    perf_sum_upload_kib_ = 0u;
    perf_sum_unready_ = 0u;
    perf_sum_sdec_cnt_ = 0u;
    perf_sum_sdec_us_ = 0u;
    perf_sum_gc_cnt_ = 0u;
    perf_sum_gc_us_ = 0u;
    perf_last_emit_us_ = current_wall_us();
    fps_ema_ = 60.0;
    frame_ms_max_ = 0.0f;
}

std::uint64_t WinterApp::current_wall_us() const noexcept {
#ifdef __SWITCH__
    return monotonic_us();
#else
    return monotonic_us() + host_wall_clock_offset_us_;
#endif
}

char WinterApp::compute_desired_boost_reason() const noexcept {
    if (save_scope_depth_ > 0) return 'S';
    if (gc_scope_depth_ > 0) return 'G';
    if (boot_boost_active_) return 'B';
    if (ui_input_state_.is_loading_transition || post_load_boost_frames_ > 0) return 'L';
    if (ui_input_state_.is_blackout_event_loading) return 'E';
    if (spike_boost_hold_frames_ > 0) return 'H';
    return '0';
}

void WinterApp::apply_cpu_boost_state() noexcept {
    if (!lifecycle_ || !lifecycle_->is_initialized() || !lifecycle_->is_full_ram_mode() ||
        !lifecycle_->is_focused() || cpu_boost_cooldown_sec_ > 0.0f) {
        active_boost_reason_ = '0';
        if (lifecycle_) lifecycle_->set_cpu_boost(false);
        return;
    }
    const char desired = compute_desired_boost_reason();
    if (desired == '0') {
        active_boost_reason_ = '0';
        cpu_boost_elapsed_sec_ = 0.0f;
        lifecycle_->set_cpu_boost(false);
        return;
    }
    lifecycle_->set_cpu_boost(true);
    active_boost_reason_ = lifecycle_->is_cpu_boost_active() ? desired : '0';
}

void WinterApp::reset_transient_boost_on_focus_loss() noexcept {
    post_load_boost_frames_ = 0;
    spike_boost_hold_frames_ = 0;
    spike_calm_streak_ = 0;
    prev_loading_transition_ = false;
    cpu_boost_elapsed_sec_ = 0.0f;
    boost_last_wall_us_ = 0u;
    active_boost_reason_ = '0';
    if (lifecycle_) {
        lifecycle_->set_cpu_boost(false);
    }
}

void WinterApp::boost_scope_trampoline(void* ctx, bool enabled, char reason) noexcept {
    if (auto* self = static_cast<WinterApp*>(ctx)) {
        self->on_boost_scope(enabled, reason);
    }
}

void WinterApp::on_boost_scope(bool enabled, char reason) noexcept {
    const char normalized = (reason == 'G') ? 'G' : 'S';
    int& depth = (normalized == 'G') ? gc_scope_depth_ : save_scope_depth_;
    if (enabled) {
        ++depth;
        apply_cpu_boost_state();
        if (lifecycle_ && lifecycle_->is_cpu_boost_active()) {
            if (normalized == 'S' || step_scope_boost_reason_ == '0') {
                step_scope_boost_reason_ = normalized;
            }
        }
    } else {
        if (depth > 0) --depth;
        apply_cpu_boost_state();
    }
}

void WinterApp::update_post_step_boost(float dt_sec) noexcept {
    const std::uint64_t now_wall_us = current_wall_us();
    float wall_dt_sec = 0.0f;
    if (boost_last_wall_us_ > 0u && now_wall_us >= boost_last_wall_us_) {
        const double raw_wall_sec =
            static_cast<double>(now_wall_us - boost_last_wall_us_) * 1e-6;
        wall_dt_sec = static_cast<float>(std::clamp(raw_wall_sec, 0.0, 10.0));
    }
    boost_last_wall_us_ = now_wall_us;
    const float boost_dt_sec = std::max(std::max(0.0f, dt_sec), wall_dt_sec);

    const bool cur_loading = ui_input_state_.is_loading_transition;
    if (boot_boost_active_ && ui_input_state_.is_map_scene && !cur_loading) {
        boot_boost_active_ = false;
    }
    if (cur_loading) {
        post_load_boost_frames_ = 0;
    } else if (prev_loading_transition_) {
        post_load_boost_frames_ = kPostLoadHoldoverFrames;
    } else if (post_load_boost_frames_ > 0) {
        --post_load_boost_frames_;
    }
    prev_loading_transition_ = cur_loading;

    float cooldown_consumed = 0.0f;
    if (cpu_boost_cooldown_sec_ > 0.0f) {
        cooldown_consumed = std::min(cpu_boost_cooldown_sec_, boost_dt_sec);
        cpu_boost_cooldown_sec_ = std::max(0.0f, cpu_boost_cooldown_sec_ - boost_dt_sec);
    }
    const float active_dt_sec = std::max(0.0f, boost_dt_sec - cooldown_consumed);

    if (cpu_boost_cooldown_sec_ > 0.0f) {
        boot_boost_active_ = false;
        post_load_boost_frames_ = 0;
        spike_boost_hold_frames_ = 0;
        spike_calm_streak_ = 0;
        cpu_boost_elapsed_sec_ = 0.0f;
        apply_cpu_boost_state();
        return;
    }

    const char desired = compute_desired_boost_reason();
    if (desired != '0') {
        cpu_boost_elapsed_sec_ += active_dt_sec;
        if (cpu_boost_elapsed_sec_ >= kMaxContinuousBoostSec) {
            boot_boost_active_ = false;
            post_load_boost_frames_ = 0;
            spike_boost_hold_frames_ = 0;
            spike_calm_streak_ = 0;
            cpu_boost_elapsed_sec_ = 0.0f;
            cpu_boost_cooldown_sec_ = kBoostCooldownSec;
        }
    } else {
        cpu_boost_elapsed_sec_ = 0.0f;
    }
    apply_cpu_boost_state();
}

void WinterApp::update_adaptive_spike_boost(std::uint64_t total_cpu_us) noexcept {
    if (cpu_boost_cooldown_sec_ > 0.0f) {
        spike_boost_hold_frames_ = 0;
        spike_calm_streak_ = 0;
        return;
    }
    if (total_cpu_us >= kSpikeBoostArmUs) {
        spike_boost_hold_frames_ = kSpikeBoostHoldFrames;
        spike_calm_streak_ = 0;
        apply_cpu_boost_state();
    } else if (spike_boost_hold_frames_ > 0) {
        --spike_boost_hold_frames_;
        if (total_cpu_us < kSpikeBoostCalmUs) {
            ++spike_calm_streak_;
            if (spike_calm_streak_ >= kSpikeBoostCalmReleaseFrames) {
                spike_boost_hold_frames_ = 0;
                spike_calm_streak_ = 0;
            }
        } else {
            spike_calm_streak_ = 0;
        }
        apply_cpu_boost_state();
    }
}

bool WinterApp::init(const WinterAppOptions& opts, std::string& err) {
    shutdown();
    err.clear();
    rendered_frames_ = 0u;
    force_fresh_submit_ = false;
    last_extract_allowed_gpu_hold_ = true;
    ui_state_valid_ = false;
    ui_state_map_id_ = -1;
    ui_state_scene_name_.clear();
    ui_state_query_count_ = 0u;
    step_accum_sec_ = 0.0;
    boot_boost_active_ = false;
    prev_loading_transition_ = false;
    post_load_boost_frames_ = 0;
    save_scope_depth_ = 0;
    gc_scope_depth_ = 0;
    spike_boost_hold_frames_ = 0;
    spike_calm_streak_ = 0;
    active_boost_reason_ = '0';
    step_scope_boost_reason_ = '0';
    cpu_boost_elapsed_sec_ = 0.0f;
    cpu_boost_cooldown_sec_ = 0.0f;
    boost_last_wall_us_ = 0u;
#ifndef __SWITCH__
    host_wall_clock_offset_us_ = 0u;
    host_forced_frame_cpu_us_ = 0u;
#endif
    reset_perf_window();

    error_log_path_ = opts.error_log_override.empty()
#ifdef __SWITCH__
        ? std::string("sdmc:/switch/WinterMemories/last_error.log")
#else
        ? std::string()
#endif
        : opts.error_log_override;

    lifecycle_ = std::make_unique<platform::AppletLifecycle>();
    if (!lifecycle_->init()) {
        err = "AppletLifecycle::init failed";
        write_fatal_log(err);
        shutdown();
        return false;
    }
    // Cold boot boost (1785 MHz) across RomFS mount, VFS preload, save init, and QuickJS boot.
    boot_boost_active_ = true;
    apply_cpu_boost_state();
    prev_focused_ = lifecycle_->is_focused();
    prev_resume_gen_ = lifecycle_->resume_generation();

    if (opts.enable_usb_telemetry) {
        usb_enabled_ = UsbTelemetry::instance().set_usb_service_enabled(
            true, lifecycle_->is_full_ram_mode());
    }

#ifdef __SWITCH__
    romfs_mounted_ = R_SUCCEEDED(romfsInit());
    const std::string shader_dir =
        opts.shader_dir_override.empty() ? std::string("romfs:/shaders") : opts.shader_dir_override;
#else
    const std::string shader_dir =
        opts.shader_dir_override.empty() ? std::string("romfs/shaders") : opts.shader_dir_override;
#endif

    fonts_ = std::make_unique<platform::SharedFontService>();
    (void)fonts_->init();

    int phys_w = 1280;
    int phys_h = 720;
    lifecycle_->current_display_size(phys_w, phys_h);

    rhi_ = std::make_unique<rhi::Deko3dBackend>();
    std::string rhi_err;
    rhi_ok_ = rhi_->init(shader_dir, phys_w, phys_h, lifecycle_->is_full_ram_mode(), rhi_err);
    if (!rhi_ok_) {
        boot_boost_active_ = false;
        apply_cpu_boost_state();
        err = "Deko3dBackend::init failed: " + rhi_err;
        write_fatal_log(err);
        shutdown();
        return false;
    }

    font_atlas_ = std::make_unique<rhi::FontAtlas>();
    font_ok_ = font_atlas_->init(*rhi_, fonts_->ui_font_chain());

    // Probe and mount game data (missing data enters the compliant 3-line missing-data screen).
    std::string vfs_err;
    if (!probe_and_mount_vfs(opts, vfs_err)) {
        boot_boost_active_ = false;
        cpu_boost_elapsed_sec_ = 0.0f;
        apply_cpu_boost_state();
        has_game_data_ = false;
        initialized_ = true;
        err = vfs_err;
        return true;
    }

    init_save_store(opts);
    // Wave 11 B9: coalesce multi-file MV save overwrites to 1 NAND commit per frame
    // (flushed after step_frame(), plus synchronously on focus loss / resume / shutdown).
    if (save_store_) {
        save_store_->set_deferred_commit(true);
    }
    input_form_ = std::make_unique<mv::SwkbdInputFormProvider>();

    mixer_ = std::make_unique<audio::AudrenMixer>();
    mixer_ok_ = mixer_->init();
    audio_sink_ = std::make_unique<MvAudrenSink>();
    if (mixer_ok_) {
        (void)audio_sink_->init(*mixer_, *vfs_);
    }

    mv_renderer_ = std::make_unique<MvDeko3dRenderer>();
    (void)mv_renderer_->init(*rhi_, pal_);
    (void)mv_renderer_->load_cursor_icons(*vfs_);

    mv::MvRuntimeConfig rcfg{};
    rcfg.vfs = vfs_.get();
    rcfg.audio = mixer_ok_ ? static_cast<mv::IMvAudioSink*>(audio_sink_.get()) : nullptr;
    rcfg.save = boosted_save_backend_ ? boosted_save_backend_.get()
                                      : static_cast<mv::IMvSaveBackend*>(save_store_.get());
    rcfg.input_form = input_form_.get();
    rcfg.cjk_fallback_fonts = fonts_->ui_font_chain();
    rcfg.nintendo_ext_font = fonts_->nintendo_ext_font();
    rcfg.text_transform = &SwitchUiSkin::transform_text;
    rcfg.boost_scope_cb = [this](bool enabled, char reason) {
        on_boost_scope(enabled, reason);
    };
    const auto os_epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    rcfg.initial_epoch_ms = resolve_initial_epoch_ms(
        opts.initial_epoch_ms, static_cast<std::int64_t>(os_epoch_ms));
    rcfg.full_ram_mode = lifecycle_->is_full_ram_mode();

    runtime_ = std::make_unique<mv::MvRuntime>();
    std::string rt_err;
    if (!runtime_->init(rcfg, rt_err)) {
        runtime_->set_boost_scope_cb({});
        if (save_store_) {
            (void)save_store_->flush_pending_commit();
        }
        boot_boost_active_ = false;
        save_scope_depth_ = 0;
        gc_scope_depth_ = 0;
        post_load_boost_frames_ = 0;
        spike_boost_hold_frames_ = 0;
        spike_calm_streak_ = 0;
        prev_loading_transition_ = false;
        cpu_boost_elapsed_sec_ = 0.0f;
        cpu_boost_cooldown_sec_ = 0.0f;
        apply_cpu_boost_state();
        err = "MvRuntime::init failed: " + rt_err;
        write_fatal_log(err);
        // Fall back safely to the missing-data screen instead of aborting on Horizon.
        runtime_->shutdown();
        runtime_.reset();
        has_game_data_ = false;
        initialized_ = true;
        return false;
    }

    overlay_.set_font_registry(runtime_->font_registry());
    input_fusion_.reset();
    boot_boost_active_ = true;
    cpu_boost_elapsed_sec_ = 0.0f;
    cpu_boost_cooldown_sec_ = 0.0f;
    boost_last_wall_us_ = 0u;
    apply_cpu_boost_state();
    has_game_data_ = true;
    initialized_ = true;
    winter::log_info("WinterApp", "Mounted %s (%zu files, idx=%d, full_ram=%d)",
                     mounted_data_dir_.c_str(), vfs_->indexed_file_count(),
                     vfs_->used_binary_index() ? 1 : 0,
                     lifecycle_->is_full_ram_mode() ? 1 : 0);
    return true;
}

InputFusionContext WinterApp::query_input_context() {
    InputFusionContext ctx{};
    ctx.canvas_vp_logical = touch_viewport_logical();
    if (runtime_ && runtime_->is_initialized()) {
        const int cur_map = runtime_->fast_current_map_id();
        const char* cur_sc_cstr = runtime_->fast_current_scene_name();
        const std::string_view cur_sc =
            cur_sc_cstr ? std::string_view(cur_sc_cstr) : std::string_view{};
        // Reuse frame N-1's post-step `ui_input_state_` on steady-state frames so
        // `query_ui_input_state()` runs ONCE per frame; refresh cleanly on boot/resume/map change.
        if (!ui_state_valid_ || cur_map != ui_state_map_id_ || cur_sc != ui_state_scene_name_) {
            runtime_->query_ui_input_state(ui_input_state_);
            ++ui_state_query_count_;
            ui_state_valid_ = true;
            ui_state_map_id_ = cur_map;
            ui_state_scene_name_.assign(cur_sc);
        }
        ctx.is_map_scene = ui_input_state_.is_map_scene;
        ctx.is_choice_or_menu = ui_input_state_.is_choice_or_menu;
        ctx.is_message_busy = ui_input_state_.is_message_busy ||
                              ui_input_state_.has_blocking_message_window;
        ctx.active_cursor_icon = ui_input_state_.active_cursor_icon;
        ctx.ui_state = &ui_input_state_;
    }
    return ctx;
}

void WinterApp::flush_focus_loss_inputs() {
    frame_events_.clear();
    input_fusion_.flush_transient_inputs(frame_events_);
    if (has_game_data_ && runtime_ && runtime_->is_initialized()) {
        for (const mv::MvInputEvent& ev : frame_events_) {
            runtime_->push_input(ev);
        }
    }
    frame_events_.clear();
    ui_state_valid_ = false;
}

void WinterApp::update_telemetry(float dt_sec, const FramePerfSample* perf,
                                 char spike_boost_reason) {
    if (!usb_enabled_ && !UsbTelemetry::instance().is_enabled()) return;

    const float ms = dt_sec * 1000.0f;
    if (ms > frame_ms_max_) frame_ms_max_ = ms;
    const double inst_fps = (dt_sec > 1e-4f) ? (1.0 / static_cast<double>(dt_sec)) : 60.0;
    fps_ema_ = fps_ema_ * 0.92 + std::clamp(inst_fps, 1.0, 120.0) * 0.08;

    int map_id = 0;
    char scene_buf[64]{};
    if (has_game_data_ && runtime_ && runtime_->is_initialized()) {
        map_id = runtime_->fast_current_map_id();
        const char* sc_name = runtime_->fast_current_scene_name();
        if (!sc_name || sc_name[0] == '\0') sc_name = "Scene_MV";
        if (std::strcmp(sc_name, "Scene_Map") == 0 && map_id >= 0) {
            std::snprintf(scene_buf, sizeof(scene_buf), "Map%03d", map_id);
        } else {
            std::snprintf(scene_buf, sizeof(scene_buf), "%.63s", sc_name);
        }
    } else {
        std::snprintf(scene_buf, sizeof(scene_buf), "MissingData");
    }

    double avg_cpu_ms = static_cast<double>(ms);
    double p95_cpu_ms = static_cast<double>(ms);
    double max_cpu_ms = static_cast<double>(frame_ms_max_);

    if (perf != nullptr) {
        const std::uint32_t sample_us = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(perf->total_cpu_us, 10'000'000ULL));
        cpu_ring_us_[cpu_ring_head_] = sample_us;
        cpu_ring_head_ = (cpu_ring_head_ + 1u) % cpu_ring_us_.size();
        if (cpu_ring_count_ < cpu_ring_us_.size()) ++cpu_ring_count_;

        const mv::MvStepPerfStats& sp = runtime_->last_step_perf();
        ++perf_win_frames_;
        perf_sum_ui_us_ += perf->ui_us;
        perf_sum_js_us_ += perf->js_us;
        perf_sum_ext_us_ += perf->ext_us;
        perf_sum_beg_us_ += perf->beg_us;
        perf_sum_vsync_us_ += perf->vsync_us;
        perf_sum_ren_us_ += perf->ren_us;
        perf_sum_end_us_ += perf->end_us;
        perf_sum_uploads_ += perf->uploads;
        perf_sum_subrects_ += perf->subrect_uploads;
        perf_sum_upload_kib_ += perf->upload_kib;
        perf_sum_unready_ += perf->skipped_unready_draws;
        perf_sum_sdec_cnt_ += sp.sync_decode_count;
        perf_sum_sdec_us_ += sp.sync_decode_us;
        perf_sum_gc_cnt_ += sp.gc_count;
        perf_sum_gc_us_ += sp.gc_us;

        if (cpu_ring_count_ > 0u) {
            std::uint64_t sum_us = 0u;
            for (std::size_t i = 0u; i < cpu_ring_count_; ++i) {
                cpu_sort_us_[i] = cpu_ring_us_[i];
                sum_us += cpu_ring_us_[i];
            }
            std::sort(cpu_sort_us_.begin(),
                      cpu_sort_us_.begin() + static_cast<std::ptrdiff_t>(cpu_ring_count_));
            const std::size_t p95_idx =
                std::min(cpu_ring_count_ - 1u, (cpu_ring_count_ * 95u) / 100u);
            avg_cpu_ms =
                static_cast<double>(sum_us) / (static_cast<double>(cpu_ring_count_) * 1000.0);
            p95_cpu_ms = static_cast<double>(cpu_sort_us_[p95_idx]) / 1000.0;
            max_cpu_ms = static_cast<double>(cpu_sort_us_[cpu_ring_count_ - 1u]) / 1000.0;
        }

        const char fade_flag = fade_flag_char(ui_input_state_.screen_brightness,
                                              ui_input_state_.is_screen_fading);

        if (rendered_frames_ > 2u && (perf->total_cpu_us > 16000ULL || dt_sec > 0.022f)) {
            SpikeLogFields sf{};
            sf.frame = rendered_frames_;
            sf.map_id = map_id;
            sf.dt_ms = static_cast<double>(dt_sec) * 1000.0;
            sf.cpu_ms = static_cast<double>(perf->total_cpu_us) / 1000.0;
            sf.ui_us = perf->ui_us;
            sf.js_us = perf->js_us;
            sf.ext_us = perf->ext_us;
            sf.beg_us = perf->beg_us;
            sf.vsync_us = perf->vsync_us;
            sf.ren_us = perf->ren_us;
            sf.end_us = perf->end_us;
            sf.upload_kib = perf->upload_kib;
            sf.skipped_unready_draws = perf->skipped_unready_draws;
            sf.sdec_count = sp.sync_decode_count;
            sf.sdec_us = sp.sync_decode_us;
            sf.sync_url = std::string_view(sp.last_sync_url);
            sf.gc_count = sp.gc_count;
            sf.gc_us = sp.gc_us;
            sf.active_event_id = ui_input_state_.active_event_id;
            sf.active_common_event_id = ui_input_state_.active_common_event_id;
            sf.interp_depth = ui_input_state_.interp_depth;
            sf.fade_flag = fade_flag;
            sf.boost_reason = spike_boost_reason;
            char line[256]{};
            (void)format_spike_log(line, sizeof(line), sf);
            winter::log_warn("SPIKE", "%s", line);
        }

        const std::uint64_t now_us = current_wall_us();
        if (perf_win_frames_ >= 60u || (now_us >= perf_last_emit_us_ + 1'000'000ULL)) {
            const std::uint64_t n = std::max<std::uint64_t>(perf_win_frames_, 1u);
            const std::size_t c1_mib = sp.core1_cache_bytes / (1024u * 1024u);
            const std::size_t vram_mib =
                rhi_ ? (rhi_->dynamic_vram_bytes() / (1024u * 1024u)) : 0u;
            PerfLogFields pf{};
            pf.map_id = map_id;
            pf.scene = scene_buf;
            pf.fps = fps_ema_;
            pf.avg_cpu_ms = avg_cpu_ms;
            pf.p95_cpu_ms = p95_cpu_ms;
            pf.max_cpu_ms = max_cpu_ms;
            pf.ui_us = perf_sum_ui_us_ / n;
            pf.js_us = perf_sum_js_us_ / n;
            pf.ext_us = perf_sum_ext_us_ / n;
            pf.beg_us = perf_sum_beg_us_ / n;
            pf.vsync_us = perf_sum_vsync_us_ / n;
            pf.ren_us = perf_sum_ren_us_ / n;
            pf.end_us = perf_sum_end_us_ / n;
            pf.cmd_count = perf->cmd_count;
            pf.merges = perf->merges;
            pf.layers = perf->layers;
            pf.held_frame = perf->held_frame;
            pf.uploads = perf_sum_uploads_;
            pf.subrect_uploads = perf_sum_subrects_;
            pf.upload_kib = perf_sum_upload_kib_;
            pf.skipped_unready_draws = perf_sum_unready_;
            pf.sdec_count = static_cast<std::uint32_t>(perf_sum_sdec_cnt_);
            pf.sdec_us = perf_sum_sdec_us_;
            pf.gc_count = static_cast<std::uint32_t>(perf_sum_gc_cnt_);
            pf.gc_us = perf_sum_gc_us_;
            pf.active_event_id = ui_input_state_.active_event_id;
            pf.active_common_event_id = ui_input_state_.active_common_event_id;
            pf.interp_depth = ui_input_state_.interp_depth;
            pf.fade_flag = fade_flag;
            pf.core1_pending = sp.core1_pending;
            pf.core1_dedup_hits = sp.core1_dedup_hits;
            pf.core1_mib = c1_mib;
            pf.vram_mib = vram_mib;
            pf.boost_reason =
                (lifecycle_ && lifecycle_->is_cpu_boost_active()) ? active_boost_reason_ : '0';
            char line[256]{};
            (void)format_perf_log(line, sizeof(line), pf);
            winter::log_info("PERF", "%s", line);

            perf_win_frames_ = 0u;
            perf_sum_ui_us_ = 0u;
            perf_sum_js_us_ = 0u;
            perf_sum_ext_us_ = 0u;
            perf_sum_beg_us_ = 0u;
            perf_sum_vsync_us_ = 0u;
            perf_sum_ren_us_ = 0u;
            perf_sum_end_us_ = 0u;
            perf_sum_uploads_ = 0u;
            perf_sum_subrects_ = 0u;
            perf_sum_upload_kib_ = 0u;
            perf_sum_unready_ = 0u;
            perf_sum_sdec_cnt_ = 0u;
            perf_sum_sdec_us_ = 0u;
            perf_sum_gc_cnt_ = 0u;
            perf_sum_gc_us_ = 0u;
            perf_last_emit_us_ = now_us;
        }
    }

    TelemetrySnapshot snap{};
    snap.fps_x10 = static_cast<std::uint32_t>(std::clamp(fps_ema_ * 10.0, 0.0, 9999.0));
    snap.frame_ms_avg_x10 = static_cast<std::uint32_t>(std::clamp(avg_cpu_ms * 10.0, 0.0, 99999.0));
    snap.frame_ms_max_x10 = static_cast<std::uint32_t>(std::clamp(max_cpu_ms * 10.0, 0.0, 99999.0));
    snap.gpu_live_textures = rhi_ ? static_cast<std::uint32_t>(rhi_->live_textures()) : 0u;
    snap.gpu_vram_used_bytes = rhi_ ? rhi_->dynamic_vram_bytes() : 0u;
    snap.audio_active_voices =
        audio_sink_ ? static_cast<std::uint32_t>(audio_sink_->live_voice_count()) : 0u;
    snap.memory_mode = lifecycle_->is_full_ram_mode() ? 1u : 0u;
    snap.set_active_scene(scene_buf);
    snap.set_active_game_id("WinterMemories");
    UsbTelemetry::instance().update_snapshot(snap);
}

bool WinterApp::tick_once(float dt_sec, const platform::InputFrame& input) {
    if (!initialized_) return false;

#ifdef WINTER_SD_LOG
    if (sdlog::active() && (input.buttons_down || input.touch_just_pressed)) {
        log_info("Input", "down=0x%llx held=0x%llx touch=%d",
                 static_cast<unsigned long long>(input.buttons_down),
                 static_cast<unsigned long long>(input.buttons_held), int(input.touch_just_pressed));
    }
#endif
    bool resumed_or_refocused = false;
    const bool focused = lifecycle_->is_focused();
    if (focused != prev_focused_) {
#ifdef WINTER_SD_LOG
        if (sdlog::active()) {
            log_info("Focus", "focused=%d", int(focused));
            sdlog::flush(true);
        }
#endif
        prev_focused_ = focused;
        if (audio_sink_) audio_sink_->set_focus_paused(!focused);
        if (!focused) {
            flush_focus_loss_inputs();
            reset_transient_boost_on_focus_loss();
            if (save_store_) (void)save_store_->flush_pending_commit();
        } else {
            step_accum_sec_ = 0.0;
            ui_state_valid_ = false;
            boost_last_wall_us_ = 0u;
            force_fresh_submit_ = true;
            resumed_or_refocused = true;
        }
    }
    const std::uint64_t rgen = lifecycle_->resume_generation();
    if (rgen != prev_resume_gen_) {
        prev_resume_gen_ = rgen;
        flush_focus_loss_inputs();
        if (save_store_) (void)save_store_->flush_pending_commit();
        step_accum_sec_ = 0.0;
        boost_last_wall_us_ = 0u;
        force_fresh_submit_ = true;
        resumed_or_refocused = true;
    }
    if (resumed_or_refocused && (usb_enabled_ || UsbTelemetry::instance().is_enabled())) {
        UsbTelemetry::instance().notify_resume();
    }

    if (!focused) {
        reset_transient_boost_on_focus_loss();
        if (save_store_) (void)save_store_->flush_pending_commit();
        lifecycle_->sleep_when_unfocused();
        return true;
    }

    int phys_w = 1280;
    int phys_h = 720;
    if (lifecycle_->consume_display_mode_changed(phys_w, phys_h) && rhi_ok_) {
        rhi_->set_display_crop(phys_w, phys_h);
        if (mv_renderer_) mv_renderer_->on_display_mode_changed();
        force_fresh_submit_ = true;
    }

    // Minimal compliant 3-line missing-data screen (`冬日狂想曲` / `未找到游戏数据` / `按 + 退出`).
    if (!has_game_data_ || !runtime_) {
        force_fresh_submit_ = false;
        boot_boost_active_ = false;
        reset_transient_boost_on_focus_loss();
        if ((input.buttons_down & ui::UiButton::Plus) != 0ULL) {
            if (save_store_) (void)save_store_->flush_pending_commit();
            return false;
        }
        if (rhi_ok_ && rhi_->begin_frame(pal_.black_pure)) {
            ui::UiKit::draw_missing_data_screen(*rhi_, font_ok_ ? font_atlas_.get() : nullptr, pal_);
            rhi_->end_frame();
            ++rendered_frames_;
        }
        update_telemetry(dt_sec, nullptr);
        return true;
    }

    step_scope_boost_reason_ = '0';
    const char pre_step_boost_reason =
        (lifecycle_ && lifecycle_->is_cpu_boost_active()) ? active_boost_reason_ : '0';

    const std::uint64_t t_pre_ui0 = monotonic_us();
    const InputFusionContext fusion_ctx = query_input_context();
    frame_events_.clear();
    input_fusion_.update(dt_sec, input, fusion_ctx, frame_events_);
    for (const mv::MvInputEvent& ev : frame_events_) {
        runtime_->push_input(ev);
    }

    const std::uint64_t t_js0 = monotonic_us();
    step_accum_sec_ = std::min(step_accum_sec_ + static_cast<double>(dt_sec), kFixedStepSec * 2.0);
    int steps = 0;
    while (step_accum_sec_ + 1e-6 >= kFixedStepSec && steps < kMaxSubstepsPerFrame) {
        runtime_->step_frame(kFixedStepSec);
        step_accum_sec_ -= kFixedStepSec;
        ++steps;
    }
    if (steps == 0) {
        runtime_->step_frame(kFixedStepSec);
    }
    // Wave 11 B9: flush any deferred save writes once per frame (4-file MV overwrite -> 1 commit).
    if (save_store_) {
        (void)save_store_->flush_pending_commit();
    }

    const std::uint64_t t_post_ui0 = monotonic_us();
    runtime_->query_ui_input_state(ui_input_state_);
    ++ui_state_query_count_;
    ui_state_valid_ = true;
    ui_state_map_id_ = runtime_->fast_current_map_id();
    const char* post_sc = runtime_->fast_current_scene_name();
    ui_state_scene_name_.assign(post_sc ? post_sc : "");
#ifdef WINTER_SD_LOG
    sdlog::scene(ui_state_map_id_, ui_state_scene_name_, int(ui_input_state_.active_event_id));
#endif

    // Unified scoped CPU boost controller (B/L/E/S/G/H + wall-clock/dt 10s cap + 3s cooldown).
    update_post_step_boost(dt_sec);

    input_fusion_.reconcile_post_step_ui(ui_input_state_);

    const std::uint64_t t_ext0 = monotonic_us();
    const bool allow_gpu_hold = !force_fresh_submit_;
    last_extract_allowed_gpu_hold_ = allow_gpu_hold;
    (void)runtime_->extract_frame(render_frame_, allow_gpu_hold,
                                  /*suppress_replaced_pc_buttons=*/false);
    if (!render_frame_.hold_previous_frame) {
        overlay_.append_to_frame(ui_input_state_, input_fusion_.focused_target_id(), pal_,
                                 render_frame_, input_fusion_.gauge_assist_tier());
    }

    const std::uint64_t t_ren_start = monotonic_us();
    std::uint64_t beg_us = 0u;
    std::uint64_t vsync_us = 0u;
    std::uint64_t ren_us = 0u;
    std::uint64_t end_us = 0u;
    const std::uint64_t merges_before = rhi_->mv_batched_quad_merges();
    const std::uint64_t layers_before = mv_renderer_->stats().layer_pushes;
    const std::uint64_t subrect_before = mv_renderer_->stats().subrect_uploads;
    const std::uint64_t unready_before = mv_renderer_->stats().skipped_unready_texture_draws;

    if (rhi_ok_ && mv_renderer_) {
        const std::uint64_t tb0 = monotonic_us();
        if (rhi_->begin_frame(pal_.black_pure)) {
            const std::uint64_t tb1 = monotonic_us();
            vsync_us = rhi_->last_vsync_wait_us();
            const std::uint64_t beg_raw = tb1 - tb0;
            beg_us = (beg_raw > vsync_us) ? (beg_raw - vsync_us) : 0u;

            CursorRenderState cursor =
                input_fusion_.cursor_state(ui_input_state_.active_cursor_icon);
            const bool normal_hub_locked =
                (ui_input_state_.gameplay_mode == mv::MvGameplayMode::NormalHub) &&
                (ui_input_state_.is_event_running ||
                 (ui_input_state_.is_picture_input_disabled &&
                  !ui_input_state_.is_parallel_selector_active &&
                  ui_input_state_.targets.empty()));
            if (!ui_input_state_.is_map_scene || ui_input_state_.is_message_busy ||
                ui_input_state_.has_blocking_message_window ||
                ui_input_state_.is_choice_or_menu || ui_input_state_.has_closing_modal_window ||
                ui_input_state_.has_active_dialogue_session || ui_input_state_.is_screen_fading ||
                normal_hub_locked) {
                cursor.visible = false;
            }
            (void)mv_renderer_->render_frame(render_frame_, cursor);
            const std::uint64_t tb2 = monotonic_us();
            ren_us = tb2 - tb1;
            rhi_->end_frame();
            const std::uint64_t tb3 = monotonic_us();
            end_us = tb3 - tb2;
            force_fresh_submit_ = false;
            ++rendered_frames_;
        } else {
            beg_us = monotonic_us() - tb0;
        }
    } else {
        force_fresh_submit_ = false;
    }

    FramePerfSample perf{};
    perf.ui_us = (t_js0 - t_pre_ui0) + (t_ext0 - t_post_ui0);
    perf.js_us = t_post_ui0 - t_js0;
    perf.ext_us = t_ren_start - t_ext0;
    perf.beg_us = beg_us;
    perf.vsync_us = vsync_us;
    perf.ren_us = ren_us;
    perf.end_us = end_us;
    perf.total_cpu_us =
        perf.ui_us + perf.js_us + perf.ext_us + perf.beg_us + perf.ren_us + perf.end_us;
#ifndef __SWITCH__
    if (host_forced_frame_cpu_us_ > 0u) {
        perf.total_cpu_us = host_forced_frame_cpu_us_;
    }
#endif
    perf.cmd_count = render_frame_.commands.size();
    perf.merges = rhi_->mv_batched_quad_merges() - merges_before;
    const MvRendererStats& rstats_after = mv_renderer_->stats();
    perf.layers = rstats_after.layer_pushes - layers_before;
    perf.uploads = rhi_->frame_upload_count();
    perf.subrect_uploads = rstats_after.subrect_uploads - subrect_before;
    perf.upload_kib = rhi_->frame_upload_bytes() / 1024ULL;
    perf.skipped_unready_draws =
        (rstats_after.skipped_unready_texture_draws >= unready_before)
            ? (rstats_after.skipped_unready_texture_draws - unready_before)
            : 0u;
    perf.held_frame = render_frame_.hold_previous_frame;

    char spike_boost_reason =
        (lifecycle_ && lifecycle_->is_cpu_boost_active()) ? active_boost_reason_ : '0';
    if (step_scope_boost_reason_ != '0') {
        spike_boost_reason = step_scope_boost_reason_;
    } else if (spike_boost_reason == '0' && pre_step_boost_reason != '0') {
        spike_boost_reason = pre_step_boost_reason;
    }

    update_telemetry(dt_sec, &perf, spike_boost_reason);
    update_adaptive_spike_boost(perf.total_cpu_us);
    return true;
}

int WinterApp::run(const WinterAppOptions& opts) {
    std::string err;
#if defined(WINTER_SD_LOG) && defined(__SWITCH__)
    struct LogSession {
        ~LogSession() {
            if (sdlog::active()) log_info("SD", "session ended");
            sdlog::stop();
        }
    } log_session;
    if (sdlog::start("sdmc:/switch/WinterMemories/logs")) {
        log_info("SD", "WinterMemories-NX debug session started");
        sdlog::flush(true);
    }
#endif
    const bool ok = init(opts, err);
    if (!initialized_) return 1;
    if (!ok && !err.empty()) {
        winter::log_error("WinterApp", "%s", err.c_str());
    }

    float dt = static_cast<float>(kFixedStepSec);
    platform::InputFrame input{};
    int loops = 0;
    while (lifecycle_->step_frame(dt, input)) {
        if (!tick_once(dt, input)) break;
#ifdef WINTER_SD_LOG
        sdlog::flush();
#endif
        ++loops;
        if (opts.max_frames > 0 && loops >= opts.max_frames) break;
    }

    shutdown();
    return 0;
}

void WinterApp::shutdown() {
    // Detach runtime boost callback FIRST so teardown/GC finalizers cannot re-enter boost control.
    if (runtime_) {
        runtime_->set_boost_scope_cb({});
    }
    boot_boost_active_ = false;
    prev_loading_transition_ = false;
    post_load_boost_frames_ = 0;
    save_scope_depth_ = 0;
    gc_scope_depth_ = 0;
    spike_boost_hold_frames_ = 0;
    spike_calm_streak_ = 0;
    active_boost_reason_ = '0';
    step_scope_boost_reason_ = '0';
    cpu_boost_elapsed_sec_ = 0.0f;
    cpu_boost_cooldown_sec_ = 0.0f;
    boost_last_wall_us_ = 0u;
#ifndef __SWITCH__
    host_wall_clock_offset_us_ = 0u;
    host_forced_frame_cpu_us_ = 0u;
#endif
    if (lifecycle_) {
        lifecycle_->set_cpu_boost(false);
    }
    if (usb_enabled_) {
        (void)UsbTelemetry::instance().set_usb_service_enabled(false, false);
        usb_enabled_ = false;
    }

    // Strict reverse-order teardown guarantees:
    //   0. Clear overlay's non-owning font registry pointer before MvRuntime destroys it
    //   1. QuickJS runtime finalizers run while audio_sink_, boosted_save_backend_, & vfs_ are alive
    //   2. Core 2 audio feeder stops before vfs_ unmounts
    //   3. All GPU textures & FontAtlas pages are released before rhi_->shutdown() (live==0)
    overlay_.set_font_registry(nullptr);
    if (runtime_) {
        runtime_->shutdown();
        runtime_.reset();
    }
    if (audio_sink_) {
        audio_sink_->shutdown();
        audio_sink_.reset();
    }
    if (mixer_) {
        if (mixer_ok_) mixer_->shutdown();
        mixer_ok_ = false;
        mixer_.reset();
    }
    input_form_.reset();
    boosted_save_backend_.reset();
    if (save_store_) {
        (void)save_store_->flush_pending_commit();
        last_shutdown_save_commit_count_ = save_store_->commit_count();
        save_store_.reset();
    }
    if (mv_renderer_) {
        mv_renderer_->shutdown();
        mv_renderer_.reset();
    }
    if (rhi_ok_ && rhi_) {
        if (font_atlas_) {
            if (font_ok_) font_atlas_->shutdown(rhi_.get());
            font_ok_ = false;
            font_atlas_.reset();
        }
        rhi_->wait_idle();
        last_shutdown_live_textures_ = rhi_->live_textures();
        rhi_->shutdown();
        rhi_ok_ = false;
    } else {
        font_ok_ = false;
        font_atlas_.reset();
    }
    rhi_.reset();

    vfs_.reset();
    if (fonts_) {
        fonts_->shutdown();
        fonts_.reset();
    }
#ifdef __SWITCH__
    if (save_mounted_) {
        (void)fsdevCommitDevice("save");
        (void)fsdevUnmountDevice("save");
        save_mounted_ = false;
    }
    if (romfs_mounted_) {
        romfsExit();
        romfs_mounted_ = false;
    }
#endif
    if (lifecycle_) {
        lifecycle_->shutdown();
        lifecycle_.reset();
    }

    render_frame_.clear();
    ui_input_state_ = mv::MvUiInputState{};
    ui_state_valid_ = false;
    ui_state_map_id_ = -1;
    ui_state_scene_name_.clear();
    force_fresh_submit_ = false;
    last_extract_allowed_gpu_hold_ = true;
    frame_events_.clear();
    has_game_data_ = false;
    initialized_ = false;
}

} // namespace winter::app
