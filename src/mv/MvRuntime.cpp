#include "mv/MvRuntime.hpp"

#include "mv/MvSceneExtractor.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace winter::mv {

// ============================================================================
// HeadlessAudioSink
// ============================================================================

AudioHandle HeadlessAudioSink::create_voice(std::string_view virtual_url) {
    const AudioHandle h = next_handle_++;
    Voice v{};
    v.url = std::string(virtual_url);
    voices_.emplace(h, std::move(v));
    ++create_count_;
    return h;
}

void HeadlessAudioSink::destroy_voice(AudioHandle h) {
    if (voices_.erase(h) > 0u) ++destroy_count_;
}

void HeadlessAudioSink::play(AudioHandle h, bool loop, double offset_sec, float volume, float pitch,
                             float pan) {
    auto it = voices_.find(h);
    if (it == voices_.end()) return;
    it->second.playing = true;
    it->second.loop = loop;
    it->second.position_sec = std::max(0.0, offset_sec);
    it->second.volume = volume;
    it->second.pitch = (pitch > 0.0f) ? pitch : 1.0f;
    it->second.pan = pan;
    it->second.fading_out = false;
    it->second.fade_remaining_sec = 0.0;
    ++play_count_;
    last_played_url_ = it->second.url;
}

void HeadlessAudioSink::stop(AudioHandle h) {
    auto it = voices_.find(h);
    if (it != voices_.end()) {
        it->second.playing = false;
        it->second.fading_out = false;
        it->second.fade_remaining_sec = 0.0;
    }
}

void HeadlessAudioSink::set_params(AudioHandle h, float volume, float pitch, float pan) {
    auto it = voices_.find(h);
    if (it == voices_.end()) return;
    it->second.volume = volume;
    it->second.pitch = (pitch > 0.0f) ? pitch : 1.0f;
    it->second.pan = pan;
}

void HeadlessAudioSink::fade_in(AudioHandle h, float) {
    auto it = voices_.find(h);
    if (it != voices_.end()) {
        it->second.fading_out = false;
        it->second.fade_remaining_sec = 0.0;
    }
}
void HeadlessAudioSink::fade_out(AudioHandle h, float duration_sec) {
    auto it = voices_.find(h);
    if (it == voices_.end() || !it->second.playing) return;
    if (duration_sec <= 0.0f) {
        stop(h);
        return;
    }
    it->second.fading_out = true;
    it->second.fade_remaining_sec = static_cast<double>(duration_sec);
}
void HeadlessAudioSink::set_master_volume(float volume) {
    master_volume_ = std::clamp(volume, 0.0f, 1.0f);
}

bool HeadlessAudioSink::is_ready(AudioHandle) const { return true; }

bool HeadlessAudioSink::is_playing(AudioHandle h) const {
    const auto it = voices_.find(h);
    return it != voices_.end() && it->second.playing;
}

double HeadlessAudioSink::seek_seconds(AudioHandle h) const {
    const auto it = voices_.find(h);
    return (it != voices_.end()) ? it->second.position_sec : 0.0;
}

void HeadlessAudioSink::tick(double dt_sec, std::vector<AudioHandle>& out_finished) {
    out_finished.clear();
    if (dt_sec <= 0.0) return;
    for (auto& kv : voices_) {
        Voice& v = kv.second;
        if (!v.playing) continue;
        v.position_sec += dt_sec * static_cast<double>(v.pitch);
        bool finished = false;
        if (v.fading_out) {
            v.fade_remaining_sec -= dt_sec;
            if (v.fade_remaining_sec <= 0.0) {
                v.fading_out = false;
                v.fade_remaining_sec = 0.0;
                finished = true;
            }
        }
        if (!v.loop && v.position_sec >= v.duration_sec) {
            finished = true;
        }
        if (finished) {
            v.playing = false;
            out_finished.push_back(kv.first);
        }
    }
}

// ============================================================================
// MvRuntime
// ============================================================================

MvRuntime::MvRuntime() = default;
MvRuntime::~MvRuntime() { shutdown(); }

bool MvRuntime::init(const MvRuntimeConfig& cfg, std::string& err) {
    shutdown();
    err.clear();
    if (!cfg.vfs || !cfg.vfs->mounted()) {
        err = "MvRuntime: VFS must be mounted before init()";
        return false;
    }

    IMvAudioSink* audio_sink = cfg.audio;
    if (!audio_sink) {
        owned_audio_ = std::make_unique<HeadlessAudioSink>();
        audio_sink = owned_audio_.get();
    }

    MvBridgeConfig bcfg{};
    bcfg.vfs = cfg.vfs;
    bcfg.audio = audio_sink;
    bcfg.save = cfg.save;
    bcfg.input_form = cfg.input_form;
    bcfg.cjk_fallback_fonts = cfg.cjk_fallback_fonts;
    bcfg.nintendo_ext_font = cfg.nintendo_ext_font;
    bcfg.text_transform = cfg.text_transform;
    bcfg.boost_scope_cb = cfg.boost_scope_cb;
    bcfg.initial_epoch_ms = cfg.initial_epoch_ms;
    bcfg.full_ram_mode = cfg.full_ram_mode;
    bcfg.js_memory_limit_bytes =
        cfg.full_ram_mode ? (768u * 1024u * 1024u) : (256u * 1024u * 1024u);
    if (!bridge_.init(bcfg, err)) {
        shutdown();
        return false;
    }

    // Load original MV 1.6.1 scripts in exact index.html order (excluding PIXI/fpsmeter/iiv,
    // which are replaced by native C++ bindings).
    static constexpr const char* kCoreScripts[] = {
        "js/libs/lz-string.js",
        "js/rpg_core.js",
        "js/rpg_managers.js",
        "js/rpg_objects.js",
        "js/rpg_scenes.js",
        "js/rpg_sprites.js",
        "js/rpg_windows.js",
        "js/plugins.js",
    };
    for (const char* path : kCoreScripts) {
        if (!bridge_.eval_vfs_script(path, err)) {
            shutdown();
            return false;
        }
    }

    // Localize untranslated user-visible Japanese plugin parameters BEFORE main.js runs
    // PluginManager.setup($plugins) (read-only sample stays completely untouched).
    if (!bridge_.patch_plugin_parameters(err)) {
        shutdown();
        return false;
    }

    // Install pre-plugin core hooks (non-NWJS, WebAudio, Decrypter bypass) BEFORE main.js runs
    // PluginManager.setup($plugins), so plugin boot-time checks see native Web mode.
    if (!bridge_.install_mv_post_hooks(err)) {
        shutdown();
        return false;
    }

    // main.js calls PluginManager.setup($plugins) (loads all 59 enabled plugins via document.body.appendChild)
    // and sets window.onload = () => SceneManager.run(Scene_Boot).
    if (!bridge_.eval_vfs_script("js/main.js", err)) {
        shutdown();
        return false;
    }
    if (!bridge_.eval_code("globalThis.__winterPluginsLoaded = true;", "<winter:mark>", err)) {
        shutdown();
        return false;
    }

    // Re-apply post-plugin hooks AFTER all 59 plugins have patched prototypes (ensures our
    // 111_InputForm intercept, PictureDrag preservation, Nupu_AnimeSetter cache cap,
    // MakeScreenMovie Safe No-Op, Sprite._needsTint bypass, Bitmap.snap, F2..F10 no-op, and
    // SceneManager._accumulator seed sit cleanly on top of the plugin chain).
    if (!bridge_.install_mv_post_hooks(err)) {
        shutdown();
        return false;
    }

    // Trigger window.onload -> SceneManager.run(Scene_Boot)
    if (!bridge_.eval_code("if (typeof window.onload === 'function') window.onload();",
                           "<winter:boot>", err)) {
        shutdown();
        return false;
    }

    initialized_ = true;
    frame_count_ = 0u;
    return true;
}

void MvRuntime::shutdown() {
    initialized_ = false;
    frame_count_ = 0u;
    has_presented_valid_frame_ = false;
    has_last_valid_frame_ = false;
    last_valid_frame_.clear();
    last_valid_pixels_.clear();
    bridge_.shutdown();
    owned_audio_.reset();
}

void MvRuntime::push_input(const MvInputEvent& ev) {
    if (initialized_) bridge_.dispatch_input(ev);
}

void MvRuntime::send_mouse_move(float x, float y) {
    MvInputEvent ev{};
    ev.kind = MvInputEventKind::MouseMove;
    ev.x = x;
    ev.y = y;
    push_input(ev);
}

void MvRuntime::send_mouse_click(float x, float y, int button, int hover_frames) {
    for (int i = 0; i < std::max(0, hover_frames); ++i) {
        send_mouse_move(x, y);
        step_frame();
    }
    MvInputEvent down{};
    down.kind = MvInputEventKind::MouseDown;
    down.button = button;
    down.x = x;
    down.y = y;
    push_input(down);
    step_frame();

    MvInputEvent up{};
    up.kind = MvInputEventKind::MouseUp;
    up.button = button;
    up.x = x;
    up.y = y;
    push_input(up);
    step_frame();
}

void MvRuntime::send_key_tap(int key_code, int hold_frames) {
    MvInputEvent down{};
    down.kind = MvInputEventKind::KeyDown;
    down.key_code = key_code;
    push_input(down);
    step_frames(std::max(1, hold_frames));

    MvInputEvent up{};
    up.kind = MvInputEventKind::KeyUp;
    up.key_code = key_code;
    push_input(up);
    step_frame();
}

void MvRuntime::step_frame(double dt_sec) {
    if (!initialized_) return;
    bridge_.step_frame(dt_sec);
    ++frame_count_;
}

void MvRuntime::step_frames(int count, double dt_sec) {
    for (int i = 0; i < count; ++i) step_frame(dt_sec);
}

void MvRuntime::save_valid_frame_snapshot(const MvRenderFrame& src) {
    last_valid_frame_.width = src.width;
    last_valid_frame_.height = src.height;
    last_valid_frame_.clear_color = src.clear_color;
    last_valid_frame_.commands = src.commands;
    last_valid_frame_.surfaces.clear();

    // Evict cached pixel snapshots for surfaces no longer referenced by this frame.
    std::vector<SurfaceId> stale_ids;
    for (const auto& kv : last_valid_pixels_) {
        if (!src.surfaces.contains(kv.first)) {
            stale_ids.push_back(kv.first);
        }
    }
    for (SurfaceId sid : stale_ids) {
        last_valid_pixels_.erase(sid);
    }

    // Incrementally copy pixel data ONLY when (width, height, dirty_gen) changed.
    for (const auto& kv : src.surfaces) {
        const SurfaceId sid = kv.first;
        const MvSurfaceView& view = kv.second;
        if (!view.rgba || view.width <= 0 || view.height <= 0) continue;
        const std::size_t nbytes =
            static_cast<std::size_t>(view.width) * static_cast<std::size_t>(view.height) * 4u;
        auto it = last_valid_pixels_.find(sid);
        if (it == last_valid_pixels_.end()) {
            CachedSurfaceSnapshot snap{};
            snap.dirty_gen = view.dirty_gen;
            snap.width = view.width;
            snap.height = view.height;
            snap.rgba.resize(nbytes);
            std::memcpy(snap.rgba.data(), view.rgba, nbytes);
            last_valid_pixels_.insert_or_assign(sid, std::move(snap));
        } else if (it->second.dirty_gen != view.dirty_gen || it->second.width != view.width ||
                   it->second.height != view.height || it->second.rgba.size() != nbytes) {
            it->second.dirty_gen = view.dirty_gen;
            it->second.width = view.width;
            it->second.height = view.height;
            it->second.rgba.resize(nbytes);
            std::memcpy(it->second.rgba.data(), view.rgba, nbytes);
        }
    }

    // Bind snapshot views AFTER all FlatMap mutations so data pointers remain stable.
    for (const auto& kv : src.surfaces) {
        const SurfaceId sid = kv.first;
        auto it = last_valid_pixels_.find(sid);
        if (it == last_valid_pixels_.end()) continue;
        const CachedSurfaceSnapshot& snap = it->second;
        last_valid_frame_.surfaces.insert_or_assign(
            sid,
            MvSurfaceView{sid, snap.dirty_gen, snap.width, snap.height, snap.rgba.data(), nullptr});
    }
    has_last_valid_frame_ = true;
}

bool MvRuntime::copy_last_valid_frame(MvRenderFrame& out_frame) const {
    if (!has_last_valid_frame_) return false;
    out_frame = last_valid_frame_;
    return true;
}

bool MvRuntime::extract_frame(MvRenderFrame& out_frame, bool allow_gpu_hold,
                              bool suppress_replaced_pc_buttons) {
    out_frame.clear();
    if (!initialized_) return false;

    const auto drain_destroyed = [&]() {
        bridge_.take_destroyed_surfaces(out_frame.destroyed_surfaces);
    };

    const bool transition_frame =
        (!bridge_.rendered_stage_this_frame() || bridge_.is_scene_transitioning());

    // GPU zero-copy hold path: never copy megabytes of CPU pixel snapshots on steady-state frames.
    if (allow_gpu_hold) {
        if (transition_frame && has_presented_valid_frame_) {
            out_frame.clear();
            out_frame.hold_previous_frame = true;
            drain_destroyed();
            return true;
        }
    } else if (has_last_valid_frame_ && transition_frame) {
        // Software-renderer path: hold last CPU pixel snapshot across 0-command transition frames.
        const bool copied = copy_last_valid_frame(out_frame);
        drain_destroyed();
        return copied;
    }

    JSContext* ctx = bridge_.context();
    JSValueConst stage = bridge_.last_rendered_stage();
    bool ok = false;
    if (JS_IsObject(stage)) {
        ok = MvSceneExtractor::extract(bridge_, stage, kMvLogicalW, kMvLogicalH, out_frame,
                                       suppress_replaced_pc_buttons);
    } else {
        // Fallback to SceneManager._scene if render has not run yet.
        const MvInternedAtoms& A = bridge_.atoms();
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue sm = JS_GetProperty(ctx, global, A.SceneManager);
        JSValue sc = JS_IsObject(sm) ? JS_GetProperty(ctx, sm, A._scene) : JS_UNDEFINED;
        ok = JS_IsObject(sc) &&
             MvSceneExtractor::extract(bridge_, sc, kMvLogicalW, kMvLogicalH, out_frame,
                                       suppress_replaced_pc_buttons);
        JS_FreeValue(ctx, sc);
        JS_FreeValue(ctx, sm);
        JS_FreeValue(ctx, global);
    }

    if (!ok || out_frame.commands.empty()) {
        if (allow_gpu_hold) {
            if (has_presented_valid_frame_) {
                out_frame.clear();
                out_frame.hold_previous_frame = true;
                drain_destroyed();
                return true;
            }
            drain_destroyed();
            return ok;
        }
        if (has_last_valid_frame_) {
            const bool copied = copy_last_valid_frame(out_frame);
            drain_destroyed();
            return copied;
        }
        drain_destroyed();
        return ok;
    }

    has_presented_valid_frame_ = true;
    if (!allow_gpu_hold) {
        save_valid_frame_snapshot(out_frame);
    }
    drain_destroyed();
    return true;
}

void MvRuntime::query_ui_input_state(MvUiInputState& out_state) {
    if (!initialized_) {
        out_state = MvUiInputState{};
        return;
    }
    bridge_.query_ui_input_state(out_state);
}

std::string MvRuntime::current_scene_name() {
    std::string out, err;
    (void)eval_to_string(
        "(SceneManager && SceneManager._scene && SceneManager._scene.constructor) "
        "? SceneManager._scene.constructor.name : ''",
        out, err);
    return out;
}

int MvRuntime::current_map_id() {
    std::string out, err;
    if (!eval_to_string("($gameMap && $gameMap.mapId) ? $gameMap.mapId() : 0", out, err)) {
        return 0;
    }
    return std::atoi(out.c_str());
}

bool MvRuntime::switch_value(int switch_id) {
    std::string out, err;
    const std::string expr = "($gameSwitches && $gameSwitches.value(" +
                             std::to_string(switch_id) + ")) ? '1' : '0'";
    return eval_to_string(expr, out, err) && out == "1";
}

int MvRuntime::variable_int(int var_id) {
    std::string out, err;
    const std::string expr = "($gameVariables) ? (Number($gameVariables.value(" +
                             std::to_string(var_id) + ")) | 0) : 0";
    if (!eval_to_string(expr, out, err)) return 0;
    return std::atoi(out.c_str());
}

std::string MvRuntime::variable_string(int var_id) {
    std::string out, err;
    const std::string expr = "($gameVariables) ? String($gameVariables.value(" +
                             std::to_string(var_id) + ")) : ''";
    (void)eval_to_string(expr, out, err);
    return out;
}

std::string MvRuntime::actor_name(int actor_id) {
    std::string out, err;
    const std::string expr = "($gameActors && $gameActors.actor(" + std::to_string(actor_id) +
                             ")) ? $gameActors.actor(" + std::to_string(actor_id) + ").name() : ''";
    (void)eval_to_string(expr, out, err);
    return out;
}

int MvRuntime::active_cursor_index() {
    // Matches MousePointerExtend parameters in Winter Memories plugins.js:
    // S78 -> url4, S10 -> url2, S11 -> url3, S25 -> url4, S8 -> url5, default -> url1.
    if (switch_value(78)) return 4;
    if (switch_value(10)) return 2;
    if (switch_value(11)) return 3;
    if (switch_value(25)) return 4;
    if (switch_value(8)) return 5;
    return 1;
}

bool MvRuntime::eval_to_string(std::string_view expr, std::string& out, std::string& err) {
    return bridge_.eval_to_string(expr, out, err);
}

bool MvRuntime::eval_script(std::string_view code, std::string& err) {
    return bridge_.eval_code(code, "<winter:eval>", err);
}

} // namespace winter::mv
