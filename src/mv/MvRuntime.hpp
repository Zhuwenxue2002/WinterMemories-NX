#pragma once

#include "mv/MvPixiBridge.hpp"
#include "mv/MvTypes.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace winter::mv {

// Lightweight deterministic audio sink for headless tests & `winter_proof` (zero hardware I/O).
class HeadlessAudioSink final : public IMvAudioSink {
public:
    struct Voice {
        std::string url;
        bool playing = false;
        bool loop = false;
        double position_sec = 0.0;
        double duration_sec = 0.5; // non-looping ME/SE completes after 0.5s so ME->BGM resume triggers
        float volume = 1.0f;
        float pitch = 1.0f;
        float pan = 0.0f;
        bool fading_out = false;
        double fade_remaining_sec = 0.0;
    };

    AudioHandle create_voice(std::string_view virtual_url) override;
    void destroy_voice(AudioHandle h) override;
    void play(AudioHandle h, bool loop, double offset_sec, float volume, float pitch, float pan) override;
    void stop(AudioHandle h) override;
    void set_params(AudioHandle h, float volume, float pitch, float pan) override;
    void fade_in(AudioHandle h, float duration_sec) override;
    void fade_out(AudioHandle h, float duration_sec) override;
    void set_master_volume(float volume) override;
    [[nodiscard]] bool is_ready(AudioHandle h) const override;
    [[nodiscard]] bool is_playing(AudioHandle h) const override;
    [[nodiscard]] double seek_seconds(AudioHandle h) const override;
    void tick(double dt_sec, std::vector<AudioHandle>& out_finished) override;

    [[nodiscard]] std::size_t play_count() const noexcept { return play_count_; }
    [[nodiscard]] std::size_t create_count() const noexcept { return create_count_; }
    [[nodiscard]] std::size_t destroy_count() const noexcept { return destroy_count_; }
    [[nodiscard]] std::size_t live_voice_count() const noexcept { return voices_.size(); }
    [[nodiscard]] float master_volume() const noexcept { return master_volume_; }
    [[nodiscard]] const std::string& last_played_url() const noexcept { return last_played_url_; }

private:
    AudioHandle next_handle_ = 1u;
    float master_volume_ = 1.0f;
    std::size_t play_count_ = 0u;
    std::size_t create_count_ = 0u;
    std::size_t destroy_count_ = 0u;
    std::string last_played_url_;
    std::unordered_map<AudioHandle, Voice> voices_;
};

struct MvRuntimeConfig {
    const vfs::RpgmvVfs* vfs = nullptr;
    IMvAudioSink* audio = nullptr;          // nullptr -> internal HeadlessAudioSink
    IMvSaveBackend* save = nullptr;         // nullptr -> no persistence (RAM-only fallback)
    IMvInputFormProvider* input_form = nullptr;
    std::span<const platform::FontFaceSpan> cjk_fallback_fonts{};
    platform::FontFaceSpan nintendo_ext_font{};
    MvTextTransformFn text_transform{};
    std::function<void(bool enabled, char reason)> boost_scope_cb{};
    std::uint64_t initial_epoch_ms = 1767225600000ULL;
    bool full_ram_mode = true;
};

// High-level RPG Maker MV 1.6.1 runtime facade (Core 0 exclusive):
// Boots `lz-string.js` + `rpg_{core,managers,objects,scenes,sprites,windows}.js` + `plugins.js`
// + all 59 enabled plugins + native post-hooks + `SceneManager.run(Scene_Boot)`.
class MvRuntime {
public:
    MvRuntime();
    ~MvRuntime();

    MvRuntime(const MvRuntime&) = delete;
    MvRuntime& operator=(const MvRuntime&) = delete;

    bool init(const MvRuntimeConfig& cfg, std::string& err);
    void shutdown();

    [[nodiscard]] bool is_initialized() const noexcept { return initialized_; }

    void push_input(const MvInputEvent& ev);
    // Convenience helpers for automated tests & Switch input fusion
    void send_mouse_move(float x, float y);
    void send_mouse_click(float x, float y, int button = 0, int hover_frames = 2);
    void send_key_tap(int key_code, int hold_frames = 2);

    void step_frame(double dt_sec = 1.0 / 60.0);
    void step_frames(int count, double dt_sec = 1.0 / 60.0);

    bool extract_frame(MvRenderFrame& out_frame, bool allow_gpu_hold = false,
                       bool suppress_replaced_pc_buttons = false);
    // Zero-JS_Eval query of active scene, selectable windows, message state, cursor icon,
    // visible interactive PictureCallCommon boxes, PictureDrag targets, and map hover hotspots.
    void query_ui_input_state(MvUiInputState& out_state);

    // Zero-JS_Eval runtime telemetry & fast scene/map accessors
    [[nodiscard]] const MvStepPerfStats& last_step_perf() const noexcept { return bridge_.last_step_perf(); }
    [[nodiscard]] int fast_current_map_id() const noexcept { return bridge_.fast_current_map_id(); }
    [[nodiscard]] const char* fast_current_scene_name() const noexcept { return bridge_.fast_current_scene_name(); }
    [[nodiscard]] const MvFontRegistry* font_registry() const noexcept { return bridge_.font_registry(); }

    // Runtime inspection & scripting probes (for tests, winter_proof, and Switch cursor skin)
    [[nodiscard]] std::string current_scene_name();
    [[nodiscard]] int current_map_id();
    [[nodiscard]] bool switch_value(int switch_id);
    [[nodiscard]] int variable_int(int var_id);
    [[nodiscard]] std::string variable_string(int var_id);
    [[nodiscard]] std::string actor_name(int actor_id);
    // Returns 1..5 corresponding to MousePointerExtend switches (S78->4, S10->2, S11->3, S25->4, S8->5, else->1).
    [[nodiscard]] int active_cursor_index();
    [[nodiscard]] bool eval_to_string(std::string_view expr, std::string& out, std::string& err);
    [[nodiscard]] bool eval_script(std::string_view code, std::string& err);

    [[nodiscard]] std::uint64_t frame_count() const noexcept { return frame_count_; }
    [[nodiscard]] std::uint64_t js_error_count() const noexcept { return bridge_.js_error_count(); }
    [[nodiscard]] std::uint64_t missing_asset_count() const noexcept {
        return bridge_.missing_asset_count();
    }
    [[nodiscard]] std::uint64_t known_missing_asset_count() const noexcept {
        return bridge_.known_missing_asset_count();
    }
    [[nodiscard]] const std::string& last_error() const noexcept { return bridge_.last_error(); }
    [[nodiscard]] std::size_t loaded_script_count() const noexcept {
        return bridge_.loaded_scripts().size();
    }
    [[nodiscard]] MvPixiBridge& bridge() noexcept { return bridge_; }
    [[nodiscard]] const MvPixiBridge& bridge() const noexcept { return bridge_; }

    void set_text_transform(MvTextTransformFn fn) { bridge_.set_text_transform(std::move(fn)); }
    void set_boost_scope_cb(std::function<void(bool enabled, char reason)> cb) {
        bridge_.set_boost_scope_cb(std::move(cb));
    }
    void set_input_form_provider(IMvInputFormProvider* provider) noexcept {
        bridge_.set_input_form_provider(provider);
    }

private:
    struct CachedSurfaceSnapshot {
        std::uint64_t dirty_gen = 0u;
        int width = 0;
        int height = 0;
        std::vector<std::uint8_t> rgba;
    };

    void save_valid_frame_snapshot(const MvRenderFrame& src);
    bool copy_last_valid_frame(MvRenderFrame& out_frame) const;

    bool initialized_ = false;
    std::uint64_t frame_count_ = 0u;
    std::unique_ptr<HeadlessAudioSink> owned_audio_;
    MvPixiBridge bridge_;

    bool has_presented_valid_frame_ = false;
    bool has_last_valid_frame_ = false;
    MvRenderFrame last_valid_frame_;
    FlatMap<SurfaceId, CachedSurfaceSnapshot> last_valid_pixels_;
};

} // namespace winter::mv
