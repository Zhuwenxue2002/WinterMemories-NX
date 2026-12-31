#pragma once

#include "app/MvDeko3dRenderer.hpp"
#include "mv/MvTypes.hpp"
#include "platform/AppletLifecycle.hpp"
#include "rhi/Types2D.hpp"

#include <cstdint>
#include <vector>

namespace winter::app {

enum class InputFocusMode : std::uint8_t {
    VirtualPointer = 0,  // Left-stick virtual pointer (shown ONLY when pointer_visible_ && !cursor_parked_)
    TouchHoverClick = 1, // Handheld capacitive touch 1:1 stage mapping
    GamepadNav = 2,      // D-pad / discrete minigame / panel nav: software cursor hidden
};

struct InputFusionContext {
    // Aspect-fit active stage rect in 1280x720 logical UI coordinates ({0,16,1280,688}).
    rhi::ViewportRect canvas_vp_logical{0, 16, 1280, 688};
    bool is_map_scene = true;
    bool is_choice_or_menu = false;
    bool is_message_busy = false;
    int active_cursor_icon = 1; // 1..5 (MousePointerExtend)
    const mv::MvUiInputState* ui_state = nullptr;
};

// Zero-variable-mutation Switch controller + capacitive touch fusion engine for 《冬日狂想曲》.
// Covers all 23 MvGameplayMode states, locked Phase 3A A1-A4 bindings, 1-frame neutral
// hover-break on cross-hotspot snaps (defeating the PictureCallCommon reverse-ID race across
// all 15 CEs), strict on-demand virtual pointer visibility, and native PictureDrag support.
class SwitchInputFusion {
public:
    static constexpr float kPointerSpeedPxPerSec = 340.0f;
    static constexpr float kShootTargetDampScale = 0.45f; // A2 locked: 0.45x precision inside shooting targets
    static constexpr float kCameraSlowScale = 0.40f;
    static constexpr float kStickDeadzone = 0.16f;
    static constexpr float kMenuStickDeadzone = 0.25f;
    static constexpr float kMenuStickRepeatSec = 0.15f;
    static constexpr float kWheelRepeatIntervalSec = 0.16f;
    static constexpr int kTouchHoverSynthFrames = 2;
    static constexpr int kMaxHoverCeWaitFrames = 6;
    static constexpr int kTasuketeHoldFrames = 30;        // A3 locked: L+R+Minus held >= 0.5s (30f) -> Key 84
    static constexpr float kParkedCursorCoord = -1000.0f;
    static constexpr float kNeutralStageX = 372.0f;
    static constexpr float kNeutralStageY = 200.0f;
    static constexpr float kNeutralRightClickX = 0.0f;
    static constexpr float kNeutralRightClickY = 0.0f;

    SwitchInputFusion() = default;

    void reset() noexcept;

    // Flushes held keys/mouse/touch/pending-click/drag states (called on HOME/sleep focus loss
    // and resume so MV TouchInput._mousePressed / _screenPressed / Input._currentState never stick).
    void flush_transient_inputs(std::vector<mv::MvInputEvent>& out);

    // Converts one hardware `InputFrame` into zero or more standard MV input events in 745x400 space.
    void update(float dt_sec, const platform::InputFrame& in, const InputFusionContext& ctx,
                std::vector<mv::MvInputEvent>& out_events);

    // Reconciles post-step `MvUiInputState` before rendering so cursor/focus state never lags 1 frame.
    void reconcile_post_step_ui(const mv::MvUiInputState& ui) noexcept;

    [[nodiscard]] CursorRenderState cursor_state(int active_cursor_icon) const noexcept;
    [[nodiscard]] InputFocusMode mode() const noexcept { return mode_; }
    [[nodiscard]] float pointer_x() const noexcept { return ptr_x_; }
    [[nodiscard]] float pointer_y() const noexcept { return ptr_y_; }
    [[nodiscard]] bool pointer_visible() const noexcept { return pointer_visible_ && !cursor_parked_; }
    [[nodiscard]] int focused_target_id() const noexcept { return snapped_target_id_; }
    [[nodiscard]] int gauge_assist_tier() const noexcept {
        return gauge_assist_active_ ? gauge_assist_target_tier_ : 0;
    }
    [[nodiscard]] bool is_gamepad_dragging() const noexcept { return gamepad_drag_active_; }
    [[nodiscard]] int waiter_lane() const noexcept { return waiter_lane_; }
    [[nodiscard]] int ring_peg_index() const noexcept { return ring_peg_idx_; }
    [[nodiscard]] int shoot_grid_index() const noexcept { return shoot_grid_idx_; }
    [[nodiscard]] int right_panel_index() const noexcept { return panel_idx_; }

private:
    enum class InputDomain : std::uint8_t {
        Unset = 0,
        ModalOrMenu,
        Dialogue,
        FadeOrLoading,
        MapGameplay,
    };

    struct PendingSyntheticClick {
        bool active = false;
        int hover_frames_left = 0;
        int hover_wait_cap = 0;
        bool wait_hover_ce = true;
        int phase = 0; // 0=neutral break, 1=hover settle / hover-CE wait, 3=up
        int button = 0;
        float x = 0.0f;
        float y = 0.0f;
    };

    struct PendingSnapHover {
        bool active = false;
        float target_x = 0.0f;
        float target_y = 0.0f;
        int target_id = 0;
        bool click_after_arrive = false;
    };

    void release_all_held_keys(std::vector<mv::MvInputEvent>& out);
    void release_pending_key(std::vector<mv::MvInputEvent>& out);
    void pulse_key_1f(int key_code, std::vector<mv::MvInputEvent>& out);
    void release_all_held_mouse(std::vector<mv::MvInputEvent>& out);
    void cancel_pending_click(std::vector<mv::MvInputEvent>& out);
    void park_cursor_if_needed(std::vector<mv::MvInputEvent>& out);
    void emit_mouse_move(float x, float y, std::vector<mv::MvInputEvent>& out);
    void emit_mouse_click_1f(float x, float y, int button, std::vector<mv::MvInputEvent>& out);
    void emit_or_defer_pcc_click(float x, float y, int button, bool hover_ce_running,
                                 std::vector<mv::MvInputEvent>& out);
    void emit_neutral_right_click_clearing_hover(const mv::MvUiInputState& ui,
                                                 std::vector<mv::MvInputEvent>& out);
    void sync_and_click_focused(const mv::MvUiInputState& ui, int button,
                                std::vector<mv::MvInputEvent>& out);
    void emit_key_sync(std::uint64_t desired_mask, std::vector<mv::MvInputEvent>& out);
    bool update_stick_pointer(float dt_sec, const platform::InputFrame& in, float speed_scale,
                              std::vector<mv::MvInputEvent>& out);
    void begin_snap_hover(int target_id, float x, float y, bool click_after,
                          std::vector<mv::MvInputEvent>& out,
                          bool skip_neutral_break = false);
    bool cycle_skill_slot(const mv::MvUiInputState& ui, std::vector<mv::MvInputEvent>& out);
    bool snap_to_heroine_target(const mv::MvUiInputState& ui, bool prefer_hscene_ids,
                                std::vector<mv::MvInputEvent>& out);
    void advance_pending_snap_hover(const mv::MvUiInputState& ui,
                                    std::vector<mv::MvInputEvent>& out);
    void advance_pending_click(bool hover_ce_running, std::vector<mv::MvInputEvent>& out);
    void start_synthetic_click(float x, float y, int hover_frames, int button, bool neutral_break,
                               bool hover_ce_running, std::vector<mv::MvInputEvent>& out,
                               bool wait_hover_ce = true);
    bool snap_dpad_to_target(float dx, float dy, const mv::MvUiInputState& ui,
                             std::vector<mv::MvInputEvent>& out);
    void update_gauge_assist(const mv::MvUiInputState& ui, const platform::InputFrame& in,
                             bool is_math_drill, std::vector<mv::MvInputEvent>& out);
    void clear_gauge_assist(std::vector<mv::MvInputEvent>& out);
    void update_right_panel_grid(bool page2, const platform::InputFrame& in,
                                 std::vector<mv::MvInputEvent>& out);
    void update_waiter_serve(const platform::InputFrame& in, std::vector<mv::MvInputEvent>& out);
    void update_ring_toss(const platform::InputFrame& in, std::vector<mv::MvInputEvent>& out);
    void update_shooting_gallery(float dt_sec, const platform::InputFrame& in,
                                 std::vector<mv::MvInputEvent>& out);
    void update_sleep_drag(float dt_sec, const mv::MvUiInputState& ui,
                           const platform::InputFrame& in, std::vector<mv::MvInputEvent>& out);
    void update_hscene(float dt_sec, const mv::MvUiInputState& ui,
                       const platform::InputFrame& in, std::vector<mv::MvInputEvent>& out);
    void update_diary(float dt_sec, const mv::MvUiInputState& ui, const platform::InputFrame& in,
                      std::vector<mv::MvInputEvent>& out);

    static bool is_inside_shooting_target(float x, float y) noexcept;
    static bool find_target_center(const mv::MvUiInputState& ui, int pic_id,
                                   float& out_x, float& out_y) noexcept;
    static const mv::MvInteractiveTarget* find_active_couple_target(
        const mv::MvUiInputState& ui) noexcept;

    InputFocusMode mode_ = InputFocusMode::VirtualPointer;
    mv::MvGameplayMode last_gameplay_mode_ = mv::MvGameplayMode::NormalHub;
    int last_map_id_ = -1;
    int last_hub_loc_ = -1;

    float ptr_x_ = 372.5f;
    float ptr_y_ = 200.0f;
    bool pointer_visible_ = false;
    bool cursor_parked_ = false;
    bool has_sent_onscreen_mouse_ = false;
    float last_sent_mouse_x_ = 0.0f;
    float last_sent_mouse_y_ = 0.0f;
    int snapped_target_id_ = 0;

    // Held states for clean balanced Down/Up edges
    std::uint64_t prev_key_held_mask_ = 0u;
    int pending_key_release_ = 0; // Held 1 full MV tick before KeyUp so Input.isTriggered() fires
    bool left_mouse_held_ = false;
    float left_mouse_x_ = kNeutralStageX;
    float left_mouse_y_ = kNeutralStageY;
    bool right_mouse_held_ = false;
    float right_mouse_x_ = kNeutralRightClickX;
    float right_mouse_y_ = kNeutralRightClickY;
    bool menu_touch_active_ = false;

    // Unified domain & boundary anti-passthrough state
    InputDomain last_domain_ = InputDomain::Unset;
    std::uint64_t suppressed_buttons_ = 0u;
    bool menu_stick_suppressed_ = false;
    bool touch_suppressed_until_release_ = false;
    bool dialogue_skip_active_ = false;
    bool suppress_carried_on_next_update_ = false;

    // Menu / grid stick repeat timers
    int menu_stick_dir_ = 0; // 0=none, 1=L, 2=U, 3=R, 4=D
    float menu_stick_accum_sec_ = 0.0f;
    float wheel_accum_sec_ = 0.0f;
    bool nav_stick_latched_ = false;

    // Anti-sticky-hover & touch synthesis pipelines
    PendingSnapHover pending_snap_hover_{};
    PendingSyntheticClick pending_click_{};
    bool touch_direct_active_ = false;
    bool position_swap_touch_preview_ = false;
    bool prev_skill_following_ = false;
    bool prev_placement_mode_ = false;
    bool need_placement_auto_snap_ = false;

    // A1: Zero-mutation closed-loop gauge assist (Map034 MathDrill & Map036 Dishwash)
    bool gauge_assist_active_ = false;
    int gauge_assist_target_tier_ = 0;       // MathDrill: 1..3; Dishwash: 0..3
    bool gauge_assist_holding_ = false;
    bool gauge_submit_when_arrived_ = false; // MathDrill arrival-latch submit
    int gauge_submit_timeout_frames_ = 0;
    int gauge_arrived_settle_frames_ = 0;
    bool gauge_stick_latched_ = false;

    // A3: tasukete 30-frame safety chord (L + R + Minus)
    int tasukete_hold_frames_ = 0;
    bool tasukete_fired_ = false;

    // Discrete minigame & panel indices
    int panel_idx_ = 0;
    int panel_hover_settle_frames_ = 0;
    int waiter_lane_ = 1;       // 0..3
    int ring_peg_idx_ = 4;      // 0..8 (starts center)
    bool ring_holding_ = false;
    int shoot_grid_idx_ = 2;    // 0..9 (starts top-center)
    bool gamepad_drag_active_ = false;
    int gamepad_drag_pic_id_ = 0;
};

} // namespace winter::app
