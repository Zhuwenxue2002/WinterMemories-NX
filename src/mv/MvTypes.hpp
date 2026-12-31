#pragma once

#include "core/FlatContainers.hpp"
#include "platform/SharedFontService.hpp"
#include "rhi/Types2D.hpp"
#include "vfs/MvImageDecoder.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace winter::mv {

class MvCanvas2D;

inline constexpr int kMvLogicalW = 745;
inline constexpr int kMvLogicalH = 400;

using SurfaceId = std::uint64_t;   // 0 = solid white / no texture
using AudioHandle = std::uint32_t; // 0 = invalid

// 1:1 aliases onto rhi::Types2D.hpp for zero-copy Deko3dBackend submission.
using MvSamplerMode = rhi::SamplerFilter; // Linear = 0, Nearest = 1
using MvBlendMode   = rhi::MvBlend;       // Normal = 0, Add = 1, Multiply = 2, Screen = 3
using MvShaderKind  = rhi::MvShaderKind;  // Quad = 0, Tone = 1
using MvColorMatrix = rhi::ColorMatrix45;

// Matches shaders/mv_quad_fsh.glsl channel-for-channel.
struct MvToneParams {
    // Sprite colorTone: rgb in [-1, 1] (= [-255..255]/255), gray in [0, 1] (= tone[3]/255).
    float tone[4]{0.0f, 0.0f, 0.0f, 0.0f};
    // Sprite blendColor: rgb in [0, 1], alpha in [0, 1] (= blendColor[3]/255).
    float blend_color[4]{0.0f, 0.0f, 0.0f, 0.0f};

    [[nodiscard]] bool is_identity() const noexcept {
        return tone[0] == 0.0f && tone[1] == 0.0f && tone[2] == 0.0f && tone[3] == 0.0f &&
               blend_color[3] == 0.0f;
    }
};

enum class MvDrawCmdKind : std::uint8_t {
    Quad = 0,      // Textured or solid quad (MvShaderKind::Quad or MvShaderKind::Tone)
    PushLayer = 1, // Push a transparent offscreen layer (WindowLayer or non-identity ToneFilter)
    ClearRect = 2, // Clear `clip_rect` inside current layer to RGBA(0,0,0,0) (WindowLayer mask)
    PopLayer = 3,  // Pop current offscreen layer and composite onto parent using shader/matrix/color/blend
};

// Pixel-space dirty rectangle in surface coordinates [0..width] x [0..height].
struct MvDirtyRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    [[nodiscard]] bool empty() const noexcept { return w <= 0 || h <= 0; }
};

// Non-owning snapshot of a canvas surface referenced by an MvRenderFrame.
struct MvSurfaceView {
    SurfaceId id = 0u;
    std::uint64_t dirty_gen = 0u; // GPU uploads only when dirty_gen advances
    int width = 0;
    int height = 0;
    const std::uint8_t* rgba = nullptr; // Tightly packed straight RGBA8 (width * height * 4 bytes)
    const MvCanvas2D* canvas = nullptr;

    // Const, side-effect-free query of dirty pixels strictly after `prev_gen`.
    // Returns true when `out_rect` covers all mutations since `prev_gen` (empty if unchanged);
    // returns false when a full surface upload is required.
    [[nodiscard]] bool dirty_rect_since(std::uint64_t prev_gen,
                                        MvDirtyRect& out_rect) const noexcept;
};

struct MvDrawCmd {
    MvDrawCmdKind kind = MvDrawCmdKind::Quad;
    MvShaderKind shader = MvShaderKind::Quad;
    MvBlendMode blend = MvBlendMode::Normal;
    MvSamplerMode sampler = MvSamplerMode::Linear;

    SurfaceId surface = 0u; // Valid when kind == Quad && !is_solid
    bool is_solid = false;

    // 4 transformed vertices in logical canvas space (TL, TR, BR, BL): (x0,y0, x1,y1, x2,y2, x3,y3)
    float pos_xy[8]{};
    // Normalized UVs (may exceed [0,1] when uv_repeat == true, wrapped via fract)
    float uv_xy[8]{};
    float uv_clamp[4]{0.0f, 0.0f, 1.0f, 1.0f}; // min_u, min_v, max_u, max_v
    bool uv_repeat = false; // True for TilingSprite (parallaxes, MOG_Weather_EX, BMSP_MapFog)

    rhi::Color4 color = rhi::Color4::rgba(255, 255, 255, 255); // rgb tint, a opacity
    MvToneParams tone{};

    // Used when shader == MvShaderKind::Tone (on Quad or PopLayer)
    MvColorMatrix color_matrix = MvColorMatrix::identity();
    float matrix_mix = 1.0f;

    // Optional scissor clip rect (or target rectangle for ClearRect) in logical canvas coords.
    bool clip_enabled = false;
    rhi::RectF clip_rect{};
};

struct MvRenderFrame {
    int width = kMvLogicalW;
    int height = kMvLogicalH;
    rhi::Color4 clear_color = rhi::Color4::rgba(0, 0, 0, 255);
    bool hold_previous_frame = false;
    std::vector<MvDrawCmd> commands;
    FlatMap<SurfaceId, MvSurfaceView> surfaces;
    std::vector<SurfaceId> destroyed_surfaces{};

    void clear() {
        hold_previous_frame = false;
        commands.clear();
        surfaces.clear();
        destroyed_surfaces.clear();
    }
};

// Per-step Core 0 & Core 1 microsecond telemetry snapshot (zero-alloc, stack-safe).
struct MvStepPerfStats {
    std::uint64_t async_drain_us = 0u;
    std::uint64_t timers_raf_us = 0u;
    std::uint64_t sync_decode_us = 0u;
    std::uint32_t sync_decode_count = 0u;
    std::uint32_t async_drain_count = 0u;
    std::size_t core1_pending = 0u;
    std::size_t core1_cache_bytes = 0u;
    std::uint64_t core1_dedup_hits = 0u;
    std::uint32_t gc_count = 0u;
    std::uint64_t gc_us = 0u;
    std::uint64_t gc_max_us = 0u;
    std::uint32_t interp_spin_yields = 0u;
    char last_sync_url[96]{};
};

// Abstract audio sink (headless mock in Phase 2, AudrenMixer bridge on Core 2 in Phase 3).
class IMvAudioSink {
public:
    virtual ~IMvAudioSink() = default;
    virtual AudioHandle create_voice(std::string_view virtual_url) = 0;
    virtual void destroy_voice(AudioHandle h) = 0;
    // volume in [0,1] (100% original MV volume, no multiplier), pitch > 0, pan in [-1,1].
    virtual void play(AudioHandle h, bool loop, double offset_sec, float volume, float pitch,
                      float pan) = 0;
    virtual void stop(AudioHandle h) = 0;
    virtual void set_params(AudioHandle h, float volume, float pitch, float pan) = 0;
    virtual void fade_in(AudioHandle h, float duration_sec) = 0;
    virtual void fade_out(AudioHandle h, float duration_sec) = 0;
    virtual void set_master_volume(float volume) = 0;
    [[nodiscard]] virtual bool is_ready(AudioHandle h) const = 0;
    [[nodiscard]] virtual bool is_playing(AudioHandle h) const = 0;
    [[nodiscard]] virtual double seek_seconds(AudioHandle h) const = 0;
    virtual void tick(double dt_sec, std::vector<AudioHandle>& out_finished) = 0;
};

// Abstract persistent key-value store backing RPG Maker MV StorageManager (localStorage mode).
class IMvSaveBackend {
public:
    virtual ~IMvSaveBackend() = default;
    virtual bool save_item(std::string_view key, std::string_view value, std::string& err) = 0;
    virtual bool load_item(std::string_view key, std::string& out_value) const = 0;
    virtual bool has_item(std::string_view key) const = 0;
    virtual bool remove_item(std::string_view key) = 0;
};

// Abstract text-input provider backing `111_InputForm` (headless preset or libnx swkbd).
struct MvInputFormRequest {
    int actor_id = 1;
    std::size_t max_chars = 4u;
    std::string initial_text;
    std::string header_text;
};

struct MvInputFormResult {
    bool submitted = false;
    std::string text; // Always valid UTF-8, <= max_chars codepoints; blank/cancel -> initial_text
};

class IMvInputFormProvider {
public:
    virtual ~IMvInputFormProvider() = default;
    virtual MvInputFormResult prompt(const MvInputFormRequest& req) = 0;
};

// Frame input event injected into MvRuntime (logical canvas coords [0..745, 0..400]).
enum class MvInputEventKind : std::uint8_t {
    KeyDown = 0,
    KeyUp = 1,
    MouseMove = 2, // Must be sent even without buttons held (PictureCallCommon hover)
    MouseDown = 3, // button: 0=left, 1=middle, 2=right (cancel/menu)
    MouseUp = 4,
    Wheel = 5,     // delta_x, delta_y (MouseWheelExtend)
    TouchStart = 6,
    TouchMove = 7,
    TouchEnd = 8,
};

struct MvInputEvent {
    MvInputEventKind kind = MvInputEventKind::MouseMove;
    int key_code = 0;
    int button = 0;
    float x = 0.0f;
    float y = 0.0f;
    float delta_x = 0.0f;
    float delta_y = 0.0f;
};

// Optional runtime text override hook (Phase 3 SwitchUiSkin; read-only sample stays untouched).
using MvTextTransformFn = std::function<std::string(std::string_view raw_text)>;

// Logical interactive target (PictureCallCommon picture or active map hover hotspot).
struct MvInteractiveTarget {
    int id = 0;        // Picture ID (1..100), or negative ID for map hover hotspots
    rhi::RectF rect{}; // Logical 745x400 bounding box (clamped to [0..745, 0..400])
    bool has_click = false;
    bool has_hover = false;
    bool has_custom_click = false;
    float click_x = 0.0f;
    float click_y = 0.0f;
    bool has_right_click = false; // PictureCallCommon trigger 2 (right-click, e.g. CE0647 Menko)
    [[nodiscard]] float hit_x() const noexcept {
        return has_custom_click ? click_x : (rect.x + rect.w * 0.5f);
    }
    [[nodiscard]] float hit_y() const noexcept {
        return has_custom_click ? click_y : (rect.y + rect.h * 0.5f);
    }
};

// Active draggable picture exported from `PictureDrag.js` (zero mutation of game variables).
struct MvDragTarget {
    int picture_id = 0;
    rhi::RectF rect{}; // Logical 745x400 bounding box
    bool allow_x = true;
    bool allow_y = true;
    bool is_dragging = false;
};

// Read-only gameplay/UI mode inferred from MV map_id, switches, and variables (ZERO mutation).
enum class MvGameplayMode : std::uint8_t {
    NormalHub = 0,         // Map010 free exploration (Sw[1], !Sw[3], !Sw[41], etc.)
    RightPanelPage1 = 1,   // Map010 right-click status/family/12-icon grid (Sw[3] && Var[20]==1)
    RightPanelPage2 = 2,   // Map010 right-click 7-town-heroine teleport finder (Sw[3] && Var[20]==2)
    HSceneGauge = 3,       // H-scene gauge/skills/swap/cum (Sw[41] || Sw[78])
    SleepDrag = 4,         // Map018..020 sleep molestation + wheel scroll + P_DRAG 61..63 (Sw[301])
    CameraAim = 5,         // Toy camera aiming mode (Sw[39])
    DiaryScreen = 6,       // Map004/Map146/Map134 Picture Diary (Sw[279] || map_id in {4,146,134})
    LaptopApp = 7,         // Doitter / Hidden Folder PC app (Sw[1052] || Sw[1056])
    Calligraphy = 8,       // Map007 Calligraphy (map_id==7 && Sw[241])
    MathDrill = 9,         // Map034 Math Drill (map_id==34 && Sw[386])
    Dishwash = 10,         // Map036 Dishwashing (map_id==36 && Sw[386])
    PullUp = 11,           // Map101 Pull-up training (map_id==101 && Sw[390])
    CampfireSelect = 12,   // Map114 Campfire recipe selection (map_id==114 && Sw[1217] && !Sw[1204])
    CampfireCook = 13,     // Map114 Campfire cooking timing gauge (map_id==114 && Sw[1208])
    MenkoMaint = 14,       // Map150 Menko remodeling/maintenance (map_id==150 && Sw[1060])
    WaiterServe = 15,      // Map155 Waiter/Serving 4 lanes (map_id==155 && Sw[1221] && !Sw[1222])
    RingToss = 16,         // Map156 Ring Toss 3x3 peg grid (map_id==156 && Sw[1181] && !Sw[1182])
    ShootingGallery = 17,  // Map157 Shooting Gallery 2x5 targets (map_id==157 && Sw[1163] && !Sw[1161])
    FishingWait = 18,      // Map010 Fishing waiting for bite (Sw[602] && !Sw[603])
    FishingHit = 19,       // Map010 Fishing active reel-in gauge (Sw[602] && Sw[603])
    MenkoBattle = 20,      // Map010 Menko card battle (Sw[626] && !Sw[632])
    CharacterSelect = 21,  // Map009 / Map053 heroine arrow selector (map_id in {9,53})
    RightClickAdvance = 22 // Map148 Harem Onsen right-click progression
};

// Per-frame UI/input state queried by Switch input fusion & SwitchGamepadOverlay (zero JS_Eval).
struct MvUiInputState {
    bool is_map_scene = false;
    bool is_choice_or_menu = false;           // Active Window_Selectable (openness > 0) or non-Map scene
    bool is_message_busy = false;             // $gameMessage or $gameMessageEx busy (non-ambient)
    bool is_event_running = false;            // $gameMap.isEventRunning()
    bool is_hover_event_running = false;      // Read-only: $gameMap._interpreter is running a PictureCallCommon hover CE (e.g. CE0010/CE0302/CE0397/CE0164)
    bool is_screen_fading = false;            // $gameScreen._brightness < 245 or SceneManager._scene fade
    bool is_loading_transition = false;       // Read-only CPU-bound loading phase (Scene_Boot / map transfer / nextScene / !mapLoaded)
    bool is_scene_changing = false;           // Read-only SceneManager._nextScene != null (scene transition in progress)
    int map_id = 0;                           // Current $gameMap.mapId() (0 if non-map)
    int active_event_id = 0;                  // Active $gameMap._interpreter eventId (0 if none)
    int active_common_event_id = 0;           // Deepest active Common Event ID (0 if none)
    std::uint8_t interp_depth = 0u;           // Active $gameMap._interpreter chain depth (0 if idle)
    std::uint8_t screen_brightness = 255u;    // Clamped $gameScreen._brightness [0..255]
    bool is_blackout_event_loading = false;   // Non-interactive blackout/fading autorun event init on Scene_Map
    int active_cursor_icon = 1;               // 1..5 (MousePointerExtend switches)
    bool is_choice_queued = false;            // $gameMessage.isChoice() or any $gameMessageEx window .isChoice()
    bool has_blocking_message_window = false; // Any non-ambient Window_Message/Ex open or busy
    bool has_closing_modal_window = false;    // Any selectable/choice/EventSelector window open & closing
    bool is_picture_input_disabled = false;   // PictureCallCommon InvalidSwitch (Switch 7) is ON
    bool has_active_dialogue_session = false; // Dialogue/choice occurred in current event or modal open/closing

    // Read-only gameplay telemetry (Phase 3B, zero variable mutation)
    MvGameplayMode gameplay_mode = MvGameplayMode::NormalHub;
    int hub_location_id = 0;                  // Var[41] current room/location ID (1..73)
    int right_panel_page = 0;                 // Var[20] right-click panel page (0/1/2)
    int skill_holder_tab = 0;                 // Var[44] skill holder tab (0..4)
    int gauge_bar_y = 350;                    // Var[180] shared gauge Y (350=bottom/0 .. 196=top/MAX)
    int gauge_level = 0;                      // Var[178] shared gauge tier (0..3)
    bool is_gauge_locked = false;             // Sw[5] LOCK state
    bool is_skill_following = false;          // Sw[25] skill icon following cursor
    bool is_position_swap = false;            // Sw[78] H-scene position swap active
    bool is_call_heroine_placement = false;   // Map010 && Sw[1636] Call Heroine placement active
    int active_couple_target_id = 0;          // HSceneGauge merged active couple target ID (Pic #31..34), or 0
    bool can_tasukete = false;                // Map010 && Sw[174] && !Sw[41]
    bool hub_shortcuts_active = false;        // Sw[1] CE0120 (Wheel) / CE0001 (Right-Click) active
    bool is_diary_secret = false;             // Sw[277] secret notebook active in Diary
    bool is_tutorial_overlay_active = false;  // Visible *_tutorial / Tutorial* picture overlay
    bool is_parallel_selector_active = false; // Map010 Sw[1158|1636|1694|1817]
    bool has_top_hp_gauge = false;            // TMMapHpGauge gaugeT visible at top center
    bool can_switch_skill_tab = false;        // CE0120 14-switch wheel tab-switch guard
    bool can_manual_cum = false;              // CE0120 / Map026 EV038 manual cum (OK/X) switch guard
    bool is_skill_tab_switching = false;      // CE0120 parallel interpreter running (+0 ErasePicture->CE0119->CE0122 gap)
    bool is_hub_transient_reload = false;     // Map010 Sw[7] brief reload (Sw[74] room walk or RightPanelPage2 close wait)
    bool can_menko_challenge = false;         // Map010 CE0647 L0-6 Menko challenge guard (Sw[622] + 6 blockers)
    rhi::RectF campfire_start_rect{};         // Map114 Pic #23 dynamic bubble rect (156x88)
    rhi::RectF gauge_rect{};                  // Visible Pic #16 H_Lgauge_* bounding box

    // PictureDrag read-only telemetry (CE0401..0403 sleep drag & any P_DRAG picture)
    bool is_picture_drag_active = false;
    std::vector<MvDragTarget> drag_targets;

    std::vector<MvInteractiveTarget> targets;
};

} // namespace winter::mv
