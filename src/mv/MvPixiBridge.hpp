#pragma once

#include "mv/MvTypes.hpp"
#include "vfs/MvImageDecodeWorker.hpp"
#include "vfs/RpgmvVfs.hpp"

#include "quickjs.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace winter::mv {

class MvCanvas2D;
class MvFontRegistry;

// Pre-interned QuickJS property atoms (allocated once in MvPixiBridge::init and freed
// BEFORE JS_FreeContext/JS_FreeRuntime to eliminate hot-path JS_GetPropertyStr hashing).
struct MvInternedAtoms {
    JSAtom worldTransform = JS_ATOM_NULL;
    JSAtom a = JS_ATOM_NULL;
    JSAtom b = JS_ATOM_NULL;
    JSAtom c = JS_ATOM_NULL;
    JSAtom d = JS_ATOM_NULL;
    JSAtom tx = JS_ATOM_NULL;
    JSAtom ty = JS_ATOM_NULL;
    JSAtom visible = JS_ATOM_NULL;
    JSAtom renderable = JS_ATOM_NULL;
    JSAtom worldAlpha = JS_ATOM_NULL;
    JSAtom children = JS_ATOM_NULL;
    JSAtom length = JS_ATOM_NULL;
    JSAtom _winterKind = JS_ATOM_NULL;
    JSAtom _winterKindId = JS_ATOM_NULL;
    JSAtom _winterSampler = JS_ATOM_NULL;
    JSAtom _winterPicUrlFlags = JS_ATOM_NULL;
    JSAtom _winterActiveCh = JS_ATOM_NULL;
    JSAtom _hasToneOrBlend = JS_ATOM_NULL;
    JSAtom _isWindow = JS_ATOM_NULL;
    JSAtom openness = JS_ATOM_NULL;
    JSAtom x = JS_ATOM_NULL;
    JSAtom y = JS_ATOM_NULL;
    JSAtom width = JS_ATOM_NULL;
    JSAtom height = JS_ATOM_NULL;
    JSAtom _width = JS_ATOM_NULL;
    JSAtom _height = JS_ATOM_NULL;
    JSAtom filters = JS_ATOM_NULL;
    JSAtom enabled = JS_ATOM_NULL;
    JSAtom isVoid = JS_ATOM_NULL;
    JSAtom matrix = JS_ATOM_NULL;
    JSAtom alpha = JS_ATOM_NULL;
    JSAtom blendMode = JS_ATOM_NULL;
    JSAtom tint = JS_ATOM_NULL;
    JSAtom anchor = JS_ATOM_NULL;
    JSAtom texture = JS_ATOM_NULL;
    JSAtom frame = JS_ATOM_NULL;
    JSAtom baseTexture = JS_ATOM_NULL;
    JSAtom _baseTexture = JS_ATOM_NULL;
    JSAtom source = JS_ATOM_NULL;
    JSAtom _surf = JS_ATOM_NULL;
    JSAtom _bitmap = JS_ATOM_NULL;
    JSAtom _url = JS_ATOM_NULL;
    JSAtom _character = JS_ATOM_NULL;
    JSAtom _pictureId = JS_ATOM_NULL;
    JSAtom scaleMode = JS_ATOM_NULL;
    JSAtom _colorTone = JS_ATOM_NULL;
    JSAtom _blendColor = JS_ATOM_NULL;
    JSAtom tilePosition = JS_ATOM_NULL;
    JSAtom tileScale = JS_ATOM_NULL;
    JSAtom _rects = JS_ATOM_NULL;
    JSAtom w = JS_ATOM_NULL;
    JSAtom h = JS_ATOM_NULL;
    JSAtom color = JS_ATOM_NULL;
    JSAtom updateTransform = JS_ATOM_NULL;
    JSAtom tilemap = JS_ATOM_NULL;
    JSAtom _winterTileZ = JS_ATOM_NULL;
    JSAtom _tileWidth = JS_ATOM_NULL;
    JSAtom _tileHeight = JS_ATOM_NULL;
    JSAtom _mapWidth = JS_ATOM_NULL;
    JSAtom _mapHeight = JS_ATOM_NULL;
    JSAtom animationFrame = JS_ATOM_NULL;
    JSAtom horizontalWrap = JS_ATOM_NULL;
    JSAtom verticalWrap = JS_ATOM_NULL;
    JSAtom origin = JS_ATOM_NULL;
    JSAtom bitmaps = JS_ATOM_NULL;
    JSAtom _mapData = JS_ATOM_NULL;
    JSAtom flags = JS_ATOM_NULL;

    // UI/input state query, PictureDrag & scene transition inspection atoms
    JSAtom SceneManager = JS_ATOM_NULL;
    JSAtom _scene = JS_ATOM_NULL;
    JSAtom _nextScene = JS_ATOM_NULL;
    JSAtom _sceneStarted = JS_ATOM_NULL;
    JSAtom constructor = JS_ATOM_NULL;
    JSAtom name = JS_ATOM_NULL;
    JSAtom _windowLayer = JS_ATOM_NULL;
    JSAtom _eventSelectorWindow = JS_ATOM_NULL;
    JSAtom _messageWindow = JS_ATOM_NULL;
    JSAtom _messageExWindows = JS_ATOM_NULL;
    JSAtom _gameMessage = JS_ATOM_NULL;
    JSAtom _hideByMessageWindowHidden = JS_ATOM_NULL;
    JSAtom _winterAmbientBubble = JS_ATOM_NULL;
    JSAtom _winterFromHover = JS_ATOM_NULL;
    JSAtom __winterMapInterpFromHover = JS_ATOM_NULL;
    JSAtom __winterHotspotGen = JS_ATOM_NULL;
    JSAtom _permissionClose = JS_ATOM_NULL;
    JSAtom _lastText = JS_ATOM_NULL;
    JSAtom _texts = JS_ATOM_NULL;
    JSAtom _choices = JS_ATOM_NULL;
    JSAtom _numInputVariableId = JS_ATOM_NULL;
    JSAtom _itemChoiceVariableId = JS_ATOM_NULL;
    JSAtom _canMovePlayer = JS_ATOM_NULL;
    JSAtom _interpreter = JS_ATOM_NULL;
    JSAtom _childInterpreter = JS_ATOM_NULL;
    JSAtom _eventId = JS_ATOM_NULL;
    JSAtom _list = JS_ATOM_NULL;
    JSAtom _winterCeId = JS_ATOM_NULL;
    JSAtom _spriteset = JS_ATOM_NULL;
    JSAtom _pictureContainer = JS_ATOM_NULL;
    JSAtom _mapHpGaugeWindow = JS_ATOM_NULL;
    JSAtom _opening = JS_ATOM_NULL;
    JSAtom _gaugeVisible = JS_ATOM_NULL;
    JSAtom _visibleMapHpGauge = JS_ATOM_NULL;
    JSAtom _visibleMapHpGauges = JS_ATOM_NULL;
    JSAtom _tone = JS_ATOM_NULL;
    JSAtom _toneDuration = JS_ATOM_NULL;
    JSAtom active = JS_ATOM_NULL;
    JSAtom opacity = JS_ATOM_NULL;
    JSAtom maxItems = JS_ATOM_NULL;
    JSAtom _index = JS_ATOM_NULL;
    JSAtom gameMessage = JS_ATOM_NULL;
    JSAtom gameMessageEx = JS_ATOM_NULL;
    JSAtom gameSwitches = JS_ATOM_NULL;
    JSAtom gameVariables = JS_ATOM_NULL;
    JSAtom gameScreen = JS_ATOM_NULL;
    JSAtom gameMap = JS_ATOM_NULL;
    JSAtom gamePlayer = JS_ATOM_NULL;
    JSAtom _transferring = JS_ATOM_NULL;
    JSAtom dataMap = JS_ATOM_NULL;
    JSAtom gameParty = JS_ATOM_NULL;
    JSAtom gameSystem = JS_ATOM_NULL;
    JSAtom _items = JS_ATOM_NULL;
    JSAtom isBusy = JS_ATOM_NULL;
    JSAtom isEmwBusy = JS_ATOM_NULL;
    JSAtom isChoice = JS_ATOM_NULL;
    JSAtom isNumberInput = JS_ATOM_NULL;
    JSAtom isItemChoice = JS_ATOM_NULL;
    JSAtom isEventRunning = JS_ATOM_NULL;
    JSAtom isAnyEventStarting = JS_ATOM_NULL;
    JSAtom _brightness = JS_ATOM_NULL;
    JSAtom _fadeDuration = JS_ATOM_NULL;
    JSAtom windows = JS_ATOM_NULL;
    JSAtom _data = JS_ATOM_NULL;
    JSAtom _pictureCidArray = JS_ATOM_NULL;
    JSAtom _pictureDidArray = JS_ATOM_NULL;
    JSAtom _pictures = JS_ATOM_NULL;
    JSAtom _opacity = JS_ATOM_NULL;
    JSAtom _isDragging = JS_ATOM_NULL;
    JSAtom dRestriction = JS_ATOM_NULL;
    JSAtom _mapId = JS_ATOM_NULL;
    JSAtom _commonEvents = JS_ATOM_NULL;
    JSAtom _commonEventId = JS_ATOM_NULL;
    JSAtom _events = JS_ATOM_NULL;
    JSAtom _pageIndex = JS_ATOM_NULL;
    JSAtom _erased = JS_ATOM_NULL;
    JSAtom _trigger = JS_ATOM_NULL;
    JSAtom event = JS_ATOM_NULL;
    JSAtom pages = JS_ATOM_NULL;
    JSAtom page = JS_ATOM_NULL;
    JSAtom trigger = JS_ATOM_NULL;
    JSAtom list = JS_ATOM_NULL;
    JSAtom code = JS_ATOM_NULL;
    JSAtom indent = JS_ATOM_NULL;
    JSAtom parameters = JS_ATOM_NULL;

    void intern(JSContext* ctx) noexcept;
    void free(JSContext* ctx) noexcept;
};

// C++ static Tilemap `_mapData` + `flags` cache reused across frames and ZLayer 0 / ZLayer 4.
struct TilemapDataCache {
    int map_id = -1;
    int map_width = 0;
    int map_height = 0;
    const void* map_data_ptr = nullptr;
    int map_data_len = 0;
    const void* flags_ptr = nullptr;
    int flags_len = 0;
    int sample_hash = 0;
    std::vector<int> map_data;
    std::vector<int> flags;

    void clear() {
        map_id = -1;
        map_width = 0;
        map_height = 0;
        map_data_ptr = nullptr;
        map_data_len = 0;
        flags_ptr = nullptr;
        flags_len = 0;
        sample_hash = 0;
        map_data.clear();
        flags.clear();
    }
};

struct MvBridgeConfig {
    const vfs::RpgmvVfs* vfs = nullptr;
    IMvAudioSink* audio = nullptr;
    IMvSaveBackend* save = nullptr;
    IMvInputFormProvider* input_form = nullptr;
    std::span<const platform::FontFaceSpan> cjk_fallback_fonts{};
    platform::FontFaceSpan nintendo_ext_font{};
    MvTextTransformFn text_transform{};
    std::function<void(bool enabled, char reason)> boost_scope_cb{};
    std::uint64_t initial_epoch_ms = 1767225600000ULL; // deterministic default (2026-01-01T00:00:00Z)
    std::size_t js_stack_limit_bytes = 512u * 1024u;   // safely inside Switch 1 MiB Core 0 main stack
    std::size_t js_memory_limit_bytes = 768u * 1024u * 1024u; // Full-RAM: fits 22 MiB CommonEvents + 22 MiB Map010 JSON
    bool full_ram_mode = true;
};

// Owns the QuickJS-ng VM (Core 0 exclusive), the C++ MvCanvas2D surface pool, the shared
// MvFontRegistry, the Core 1 MvImageDecodeWorker, deterministic virtual timers/RAF queue,
// and all native bindings exposing HTML5 DOM / Canvas2D / PIXI v4 / WebAudio / StorageManager
// / XHR / 111_InputForm to RPG Maker MV 1.6.1.
class MvPixiBridge {
public:
    MvPixiBridge();
    ~MvPixiBridge();

    MvPixiBridge(const MvPixiBridge&) = delete;
    MvPixiBridge& operator=(const MvPixiBridge&) = delete;

    bool init(const MvBridgeConfig& cfg, std::string& err);
    void shutdown();

    [[nodiscard]] bool is_initialized() const noexcept { return ctx_ != nullptr; }
    [[nodiscard]] JSRuntime* runtime() const noexcept { return rt_; }
    [[nodiscard]] JSContext* context() const noexcept { return ctx_; }
    [[nodiscard]] const MvInternedAtoms& atoms() const noexcept { return atoms_; }
    [[nodiscard]] const MvFontRegistry* font_registry() const noexcept { return fonts_.get(); }
    [[nodiscard]] TilemapDataCache& tilemap_cache() noexcept { return tilemap_cache_; }
    [[nodiscard]] vfs::MvImageDecodeWorker& decode_worker() noexcept { return decode_worker_; }
    [[nodiscard]] const vfs::MvImageDecodeWorker& decode_worker() const noexcept {
        return decode_worker_;
    }

    // Evaluates a script string or a VFS script file; logs & records any JS exception.
    bool eval_code(std::string_view code, std::string_view filename, std::string& err);
    bool eval_vfs_script(std::string_view virtual_path, std::string& err);
    // Patches $plugins user-visible untranslated Japanese parameters BEFORE main.js runs PluginManager.setup.
    bool patch_plugin_parameters(std::string& err);
    // Installs post-plugin MV overrides (ImageCache.limit, Sprite_Picture fast path, PictureDrag,
    // Nupu_AnimeSetter cache cap & nested path support, MakeScreenMovie Safe No-Op, Window lazy skin/tone,
    // PictureAnimation async/ghost guard, DTextPicture outline margin, Sprite._needsTint bypass, etc.).
    bool install_mv_post_hooks(std::string& err);

    // Advances dirty-rect epoch, drains Core 1 completed image decodes, advances virtual clock,
    // fires due timers + pending RAF callbacks, drains microtasks, and pumps audio stop callbacks.
    void step_frame(double dt_sec);
    void dispatch_input(const MvInputEvent& ev);

    // Zero-JS_Eval UI/input state query backed by pre-interned JSAtoms.
    void query_ui_input_state(MvUiInputState& out_state);

    // Surface pool & JS object helpers (used by MvSceneExtractor and tests)
    [[nodiscard]] MvCanvas2D* find_surface(SurfaceId id) const noexcept;
    [[nodiscard]] SurfaceId surface_id_from_js(JSValueConst val) const noexcept;
    [[nodiscard]] SurfaceId create_surface(int width, int height);
    void destroy_surface(SurfaceId id) noexcept;
    void take_destroyed_surfaces(std::vector<SurfaceId>& out);
    [[nodiscard]] std::size_t live_surface_count() const noexcept { return surfaces_.size(); }

    // Returns a borrowed (un-duped) JSValue of the last rendered stage, or JS_UNDEFINED.
    [[nodiscard]] JSValueConst last_rendered_stage() const noexcept { return last_stage_; }
    [[nodiscard]] bool rendered_stage_this_frame() const noexcept {
        return rendered_stage_this_frame_;
    }
    [[nodiscard]] bool is_scene_transitioning() const noexcept;

    // Evaluates an arbitrary JS expression and converts the result to UTF-8 string.
    [[nodiscard]] bool eval_to_string(std::string_view expr, std::string& out, std::string& err);

    // Diagnostics & runtime telemetry
    [[nodiscard]] std::uint64_t js_error_count() const noexcept { return js_error_count_; }
    [[nodiscard]] std::uint64_t missing_asset_count() const noexcept { return missing_asset_count_; }
    [[nodiscard]] std::uint64_t known_missing_asset_count() const noexcept {
        return known_missing_asset_count_;
    }
    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }
    [[nodiscard]] double virtual_now_ms() const noexcept { return now_ms_; }
    [[nodiscard]] const std::vector<std::string>& loaded_scripts() const noexcept {
        return loaded_scripts_;
    }
    [[nodiscard]] const MvStepPerfStats& last_step_perf() const noexcept {
        return last_step_perf_;
    }
    [[nodiscard]] int fast_current_map_id() const noexcept { return fast_current_map_id_; }
    [[nodiscard]] const char* fast_current_scene_name() const noexcept {
        return fast_current_scene_name_;
    }
    [[nodiscard]] std::size_t tracked_js_malloc_bytes() const noexcept {
        return js_malloc_tracker_.live_bytes;
    }
    // Bit-exact RPG Maker MV LZString compressToBase64 / decompressFromBase64 (vanilla .rpgsave).
    [[nodiscard]] static std::string lz_compress_to_base64(std::string_view utf8);
    [[nodiscard]] static bool lz_decompress_from_base64(std::string_view b64,
                                                        std::string& out_utf8);
    void set_text_transform(MvTextTransformFn fn);
    void set_boost_scope_cb(std::function<void(bool enabled, char reason)> cb) {
        boost_scope_cb_ = std::move(cb);
    }
    void set_input_form_provider(IMvInputFormProvider* provider) noexcept { input_form_ = provider; }
    void record_js_exception(std::string_view context_label);
    void drain_jobs();
    // Calls stage.updateTransform() under JsStackTopGuard (used by MvSceneExtractor fallback path).
    void call_stage_update_transform(JSValueConst stage);

    // Internal hooks called from static QuickJS C callbacks
    static MvPixiBridge* from_ctx(JSContext* ctx) noexcept;
    void set_last_rendered_stage(JSValueConst stage);
    void register_audio_listener(AudioHandle h, JSValueConst web_audio_obj);
    void unregister_audio_listener(AudioHandle h);
    [[nodiscard]] std::size_t pinned_audio_listener_count() const noexcept {
        return audio_objs_.size();
    }

private:
    struct TimerEntry {
        std::uint32_t id = 0u;
        double fire_ms = 0.0;
        double interval_ms = 0.0; // > 0 for setInterval
        bool cancelled = false;
        JSValue fn = JS_UNDEFINED;
    };

    struct RafEntry {
        std::uint32_t id = 0u;
        bool cancelled = false;
        JSValue fn = JS_UNDEFINED;
    };

    struct PendingAsyncDecode {
        SurfaceId surface_id = 0u;
        std::string url;
        JSValue on_done = JS_UNDEFINED;
    };

    struct JsMallocTracker {
        std::size_t live_bytes = 0u;
    };

    struct HotspotOp {
        enum class Kind : std::uint8_t {
            EndIf = 0,
            Else = 1,
            SwitchCond = 2,
            VarCond = 3,
            BoundsVar = 4,
            AlwaysFalse = 5,
            HasItem = 6,
            SetSpotVar = 7,
        };
        Kind kind = Kind::EndIf;
        std::int16_t indent = 0;
        std::int16_t id_a = 0;      // switch_id, var_id, or item_id
        std::int8_t rhs_kind = 0;   // 0=const, 1=var (or want_on for SwitchCond)
        std::int8_t cmp_op = 0;     // 0:==, 1:>=, 2:<=, 3:>, 4:<, 5:!=
        std::int32_t rhs_val = 0;
    };

    struct CompiledParallelHotspotPage {
        int event_index = 0;
        int page_index = -1;
        const void* page_ptr = nullptr;
        bool has_hover_bounds = false;
        std::vector<HotspotOp> ops;
    };

    struct PicHitGeom {
        std::size_t target_idx = 0u;
        int pic_id = 0;
        int z_order_idx = 0;
        const MvCanvas2D* canvas = nullptr;
        float ma = 1.0f;
        float mb = 0.0f;
        float mc = 0.0f;
        float md = 1.0f;
        float mtx = 0.0f;
        float mty = 0.0f;
        float ax = 0.0f;
        float ay = 0.0f;
        float fx = 0.0f;
        float fy = 0.0f;
        float fw = 0.0f;
        float fh = 0.0f;
        rhi::RectF rect{};
        bool valid = false;
    };

    [[nodiscard]] static bool is_pic_opaque_at(const PicHitGeom& g, float lx, float ly) noexcept;
    [[nodiscard]] static bool is_occluded_by_higher_z(
        std::span<const PicHitGeom> geoms, std::size_t self_geom_idx, float rx, float ry,
        bool is_hscene_couple_mode, int active_h_pic) noexcept;
    [[nodiscard]] static bool find_opaque_click_on_pic(
        const PicHitGeom& g, std::span<const PicHitGeom> geoms, std::size_t self_geom_idx,
        bool is_hscene_couple_mode, int active_h_pic, float& out_x, float& out_y) noexcept;
    static void resolve_all_pcc_hit_points(std::vector<MvInteractiveTarget>& targets,
                                           std::span<const PicHitGeom> geoms,
                                           bool is_hscene_couple_mode, int active_h_pic) noexcept;
    static void merge_active_h_couple(MvUiInputState& out_state, int active_h_pic,
                                      std::span<const PicHitGeom> geoms,
                                      const std::array<int, 4>& couple_geom_idx);

    static void register_native_bindings(JSContext* ctx, MvPixiBridge* self);
    static void qjs_gc_hook(JSRuntime* rt, int is_end, void* opaque);
    static void canvas_finalizer(JSRuntime* rt, JSValue val);
    static void audio_finalizer(JSRuntime* rt, JSValue val);
    JSValue wrap_surface_object(SurfaceId id);
    JSValue wrap_audio_handle(AudioHandle h);
    [[nodiscard]] AudioHandle audio_handle_from_js(JSValueConst val) const noexcept;
    bool load_font_from_vfs(std::string_view family, std::string_view url);
    void maybe_prewarm_heroine_tachi(std::string_view url);
    std::uint32_t drain_async_decodes();
    void update_fast_scene_map_state() noexcept;
    void notify_audio_finished(const std::vector<AudioHandle>& finished);
    void clear_timers_and_refs();

    // Static C callbacks bound onto globalThis.__winter
    static JSValue js_canvas_create(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_resize(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_load_url(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_load_url_async(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_save(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_restore(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_alpha(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_gco(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_transform(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_fill_css(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_fill_grad(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_stroke_css(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_line_width(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_font(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_align(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_set_baseline(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_clear_rect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_fill_rect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_stroke_rect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_begin_path(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_close_path(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_move_to(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_line_to(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_rect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_arc(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_clip(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_fill(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_stroke(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_draw_image(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_measure_text(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_fill_text(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_stroke_text(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_get_alpha_pixel(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_get_pixel(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_get_image_data(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_put_image_data(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_adjust_tone(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_rotate_hue(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_blur(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_to_data_url(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_canvas_mark_dirty(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

    static JSValue js_vfs_read_text(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_vfs_read_binary(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_vfs_image_exists(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_image_prefetch(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_eval_script(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_load_font(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

    static JSValue js_audio_create(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_destroy(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_play(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_stop(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_set_params(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_fade_in(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_fade_out(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_set_master_vol(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_is_ready(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_is_playing(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_audio_seek(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

    static JSValue js_storage_get(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_storage_set(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_storage_remove(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

    static JSValue js_input_form_prompt(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_snap_stage(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_record_stage(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_now_ms(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_epoch_ms(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_set_timeout(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_set_interval(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_clear_timer(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_raf(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_cancel_raf(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_log(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_transform_text(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_set_pcc_invalid_switch(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_tune_gc(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_boost_scope(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_fast_step_list(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_lz_compress_to_base64(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
    static JSValue js_lz_decompress_from_base64(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

    JSRuntime* rt_ = nullptr;
    JSContext* ctx_ = nullptr;
    JsMallocTracker js_malloc_tracker_{};
    JSClassID surface_class_id_ = 0u;
    JSClassID audio_class_id_ = 0u;
    std::uint32_t js_entry_depth_ = 0u;
    JSValue last_stage_ = JS_UNDEFINED;
    bool rendered_stage_this_frame_ = false;
    bool full_ram_mode_ = true;
    std::uint64_t frame_epoch_ = 1u;
    int pcc_invalid_switch_id_ = 7; // Dynamically synced from PictureCallCommon plugin parameters

    MvInternedAtoms atoms_{};
    TilemapDataCache tilemap_cache_{};
    int hotspot_cache_map_id_ = -1;
    std::vector<int> parallel_capable_event_indices_;
    std::vector<CompiledParallelHotspotPage> hotspot_cache_;
    int sec5_cache_map_id_ = -1;
    int sec5_cache_gen_ = -1;
    std::vector<MvInteractiveTarget> sec5_cached_raw_targets_;
    std::vector<PicHitGeom> pic_hit_geoms_;
    std::string last_prewarmed_tachi_;
    std::vector<std::string> full_ram_prewarmed_tachi_;
    std::size_t last_gc_live_bytes_ = 0u;
    bool event_had_modal_ = false;
    int event_modal_map_id_ = -1;
    MvStepPerfStats last_step_perf_{};
    int fast_current_map_id_ = 0;
    char fast_current_scene_name_[64]{};

    const vfs::RpgmvVfs* vfs_ = nullptr;
    IMvAudioSink* audio_ = nullptr;
    IMvSaveBackend* save_ = nullptr;
    IMvInputFormProvider* input_form_ = nullptr;
    MvTextTransformFn text_transform_{};
    std::function<void(bool enabled, char reason)> boost_scope_cb_{};
    std::uint64_t gc_start_us_ = 0u;
    bool gc_in_progress_ = false;

    std::unique_ptr<MvFontRegistry> fonts_;
    vfs::MvImageDecodeWorker decode_worker_;
    std::uint64_t next_async_decode_id_ = 1u;
    std::unordered_map<std::uint64_t, PendingAsyncDecode> pending_async_decodes_;

    SurfaceId next_surface_id_ = 1u;
    std::unordered_map<SurfaceId, std::unique_ptr<MvCanvas2D>> surfaces_;
    std::vector<SurfaceId> destroyed_surfaces_;
    std::unordered_map<AudioHandle, JSValue> audio_objs_;

    double now_ms_ = 0.0;
    std::uint64_t base_epoch_ms_ = 1767225600000ULL;
    std::uint32_t next_timer_id_ = 1u;
    std::vector<TimerEntry> timers_;
    std::vector<RafEntry> rafs_;

    std::uint64_t js_error_count_ = 0u;
    std::uint64_t missing_asset_count_ = 0u;
    std::uint64_t known_missing_asset_count_ = 0u;
    std::string last_error_;
    std::vector<std::string> loaded_scripts_;
};

} // namespace winter::mv
