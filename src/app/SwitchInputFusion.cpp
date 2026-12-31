#include "app/SwitchInputFusion.hpp"

#include "ui/UiKit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace winter::app {

namespace {

namespace Btn = ui::UiButton;

constexpr float kMinX = 0.0f;
constexpr float kMaxX = static_cast<float>(mv::kMvLogicalW - 1);
constexpr float kMinY = 0.0f;
constexpr float kMaxY = static_cast<float>(mv::kMvLogicalH - 1);

// Internal bit positions for held MV virtual keyboard keys.
constexpr std::uint64_t kKeyLeft    = 1ULL << 0; // 37
constexpr std::uint64_t kKeyUp      = 1ULL << 1; // 38
constexpr std::uint64_t kKeyRight   = 1ULL << 2; // 39
constexpr std::uint64_t kKeyDown    = 1ULL << 3; // 40
constexpr std::uint64_t kKeyOk      = 1ULL << 4; // 13 (Enter / Z)
constexpr std::uint64_t kKeyEscape  = 1ULL << 5; // 27 (Escape / X)
constexpr std::uint64_t kKeyShift   = 1ULL << 6; // 16 (Hide window)
constexpr std::uint64_t kKeyControl = 1ULL << 7; // 17 (Skip message)
constexpr std::uint64_t kKeyPageUp  = 1ULL << 8; // 33 (L)
constexpr std::uint64_t kKeyPageDn  = 1ULL << 9; // 34 (R)

struct KeyMapEntry {
    std::uint64_t bit;
    int code;
};
constexpr std::array<KeyMapEntry, 10> kKeyTable{{
    {kKeyLeft, 37},
    {kKeyUp, 38},
    {kKeyRight, 39},
    {kKeyDown, 40},
    {kKeyOk, 13},
    {kKeyEscape, 27},
    {kKeyShift, 16},
    {kKeyControl, 17},
    {kKeyPageUp, 33},
    {kKeyPageDn, 34},
}};

// Map155 WaiterServe 4 lane centers (EV04: [0..185], [186..371], [372..560], [561..750]).
constexpr std::array<float, 4> kWaiterLaneX{93.0f, 279.0f, 466.0f, 655.0f};

// Map156 RingToss 3x3 peg centers (EV25 exact verified rects).
struct Pt2 {
    float x;
    float y;
};
constexpr std::array<Pt2, 9> kRingPegCenters{{
    {240.0f, 85.0f},  {376.0f, 85.0f},  {502.0f, 85.0f},
    {225.0f, 137.0f}, {376.0f, 137.0f}, {523.0f, 137.0f},
    {200.0f, 202.0f}, {376.0f, 202.0f}, {550.0f, 202.0f},
}};

// Map157 ShootingGallery 2x5 target bodies (EV20..24 top y=100..200, EV35..39 bottom y=235..335)
// and non-auto-headshot jump landing points (inside target body, slightly offset from the 14x10
// bullseye center so genuine left-stick 0.45x aiming skill is preserved per locked A2!).
constexpr std::array<float, 5> kShootColBaseX{210.0f, 310.0f, 410.0f, 510.0f, 610.0f};
constexpr std::array<float, 2> kShootRowBaseY{100.0f, 235.0f};
constexpr std::array<Pt2, 10> kShootJumpPoints{{
    {257.0f, 133.0f}, {358.0f, 133.0f}, {455.0f, 133.0f}, {555.0f, 133.0f}, {655.0f, 133.0f},
    {257.0f, 269.0f}, {358.0f, 269.0f}, {458.0f, 269.0f}, {558.0f, 269.0f}, {658.0f, 269.0f},
}};

// Map010 Right-click panel Page 1 (Var[20]==1): 5 top rows + 3x4 bottom icons (17 items).
constexpr std::array<Pt2, 17> kRightPanel1Pts{{
    {657.0f, 42.0f},  {657.0f, 82.0f},  {657.0f, 122.0f}, {657.0f, 162.0f}, {657.0f, 202.0f},
    {604.0f, 285.0f}, {639.0f, 285.0f}, {674.0f, 285.0f}, {709.0f, 285.0f},
    {604.0f, 323.0f}, {639.0f, 323.0f}, {674.0f, 323.0f}, {709.0f, 323.0f},
    {604.0f, 361.0f}, {639.0f, 361.0f}, {674.0f, 361.0f}, {709.0f, 361.0f},
}};

// Map010 Right-click panel Page 2 (Var[20]==2): 7 town heroine rows + 1x4 bottom icons (11 items).
constexpr std::array<Pt2, 11> kRightPanel2Pts{{
    {657.0f, 42.0f},  {657.0f, 82.0f},  {657.0f, 122.0f}, {657.0f, 162.0f},
    {657.0f, 202.0f}, {657.0f, 242.0f}, {657.0f, 282.0f},
    {605.0f, 363.0f}, {642.0f, 363.0f}, {679.0f, 363.0f}, {716.0f, 363.0f},
}};

// Var[180] closed-loop gauge target centers for tiers 1/2/3 (350=bottom/0 .. 196=top/MAX).
constexpr int kGaugeTierY[4] = {350, 312, 260, 214};
constexpr int kGaugeHysteresisPx = 6;

inline bool is_direct_touch_mode(mv::MvGameplayMode m) noexcept {
    switch (m) {
    case mv::MvGameplayMode::Calligraphy:
    case mv::MvGameplayMode::MathDrill:
    case mv::MvGameplayMode::Dishwash:
    case mv::MvGameplayMode::PullUp:
    case mv::MvGameplayMode::CampfireCook:
    case mv::MvGameplayMode::WaiterServe:
    case mv::MvGameplayMode::RingToss:
    case mv::MvGameplayMode::ShootingGallery:
    case mv::MvGameplayMode::FishingHit:
    case mv::MvGameplayMode::MenkoBattle:
    case mv::MvGameplayMode::SleepDrag:
    case mv::MvGameplayMode::HSceneGauge:
        return true;
    default:
        return false;
    }
}

inline bool is_discrete_no_cursor_mode(mv::MvGameplayMode m) noexcept {
    switch (m) {
    case mv::MvGameplayMode::RightPanelPage1:
    case mv::MvGameplayMode::RightPanelPage2:
    case mv::MvGameplayMode::Calligraphy:
    case mv::MvGameplayMode::MathDrill:
    case mv::MvGameplayMode::Dishwash:
    case mv::MvGameplayMode::PullUp:
    case mv::MvGameplayMode::CampfireSelect:
    case mv::MvGameplayMode::CampfireCook:
    case mv::MvGameplayMode::WaiterServe:
    case mv::MvGameplayMode::RingToss:
    case mv::MvGameplayMode::ShootingGallery: // Uses native Pic #97 shooting_aim_0000 crosshair
    case mv::MvGameplayMode::FishingWait:
    case mv::MvGameplayMode::FishingHit:
    case mv::MvGameplayMode::MenkoBattle:
    case mv::MvGameplayMode::CharacterSelect:
    case mv::MvGameplayMode::RightClickAdvance:
        return true;
    default:
        return false;
    }
}

} // namespace

void SwitchInputFusion::reset() noexcept {
    mode_ = InputFocusMode::VirtualPointer;
    last_gameplay_mode_ = mv::MvGameplayMode::NormalHub;
    last_map_id_ = -1;
    last_hub_loc_ = -1;
    ptr_x_ = 372.5f;
    ptr_y_ = 200.0f;
    pointer_visible_ = false;
    cursor_parked_ = false;
    has_sent_onscreen_mouse_ = false;
    last_sent_mouse_x_ = 0.0f;
    last_sent_mouse_y_ = 0.0f;
    snapped_target_id_ = 0;
    prev_key_held_mask_ = 0u;
    pending_key_release_ = 0;
    left_mouse_held_ = false;
    right_mouse_held_ = false;
    menu_touch_active_ = false;
    last_domain_ = InputDomain::Unset;
    suppressed_buttons_ = 0u;
    menu_stick_suppressed_ = false;
    touch_suppressed_until_release_ = false;
    dialogue_skip_active_ = false;
    suppress_carried_on_next_update_ = false;
    menu_stick_dir_ = 0;
    menu_stick_accum_sec_ = 0.0f;
    wheel_accum_sec_ = 0.0f;
    nav_stick_latched_ = false;
    pending_snap_hover_ = PendingSnapHover{};
    pending_click_ = PendingSyntheticClick{};
    touch_direct_active_ = false;
    position_swap_touch_preview_ = false;
    prev_skill_following_ = false;
    prev_placement_mode_ = false;
    need_placement_auto_snap_ = false;
    gauge_assist_active_ = false;
    gauge_assist_target_tier_ = 0;
    gauge_assist_holding_ = false;
    gauge_submit_when_arrived_ = false;
    gauge_submit_timeout_frames_ = 0;
    gauge_arrived_settle_frames_ = 0;
    gauge_stick_latched_ = false;
    tasukete_hold_frames_ = 0;
    tasukete_fired_ = false;
    panel_idx_ = 0;
    panel_hover_settle_frames_ = 0;
    waiter_lane_ = 1;
    ring_peg_idx_ = 4;
    ring_holding_ = false;
    shoot_grid_idx_ = 2;
    gamepad_drag_active_ = false;
    gamepad_drag_pic_id_ = 0;
}

bool SwitchInputFusion::is_inside_shooting_target(float x, float y) noexcept {
    for (float ry : kShootRowBaseY) {
        if (y < ry || y > ry + 100.0f) continue;
        for (float rx : kShootColBaseX) {
            if (x >= rx && x <= rx + 70.0f) return true;
        }
    }
    return false;
}

bool SwitchInputFusion::find_target_center(const mv::MvUiInputState& ui, int pic_id,
                                           float& out_x, float& out_y) noexcept {
    for (const auto& t : ui.targets) {
        if (t.id == pic_id && t.rect.w >= 2.0f && t.rect.h >= 2.0f) {
            out_x = t.hit_x();
            out_y = t.hit_y();
            return true;
        }
    }
    return false;
}

const mv::MvInteractiveTarget* SwitchInputFusion::find_active_couple_target(
    const mv::MvUiInputState& ui) noexcept {
    if (ui.active_couple_target_id == 0) return nullptr;
    for (const auto& t : ui.targets) {
        if (t.id == ui.active_couple_target_id && (t.has_click || t.has_hover)) {
            return &t;
        }
    }
    return nullptr;
}

void SwitchInputFusion::release_pending_key(std::vector<mv::MvInputEvent>& out) {
    if (pending_key_release_ != 0) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::KeyUp, pending_key_release_, 0,
                                       0.0f, 0.0f, 0.0f, 0.0f});
        pending_key_release_ = 0;
    }
}

void SwitchInputFusion::pulse_key_1f(int key_code, std::vector<mv::MvInputEvent>& out) {
    release_pending_key(out);
    out.push_back(mv::MvInputEvent{mv::MvInputEventKind::KeyDown, key_code, 0,
                                   0.0f, 0.0f, 0.0f, 0.0f});
    pending_key_release_ = key_code;
}

void SwitchInputFusion::release_all_held_keys(std::vector<mv::MvInputEvent>& out) {
    emit_key_sync(0u, out);
    release_pending_key(out);
}

void SwitchInputFusion::cancel_pending_click(std::vector<mv::MvInputEvent>& out) {
    if (pending_click_.active && pending_click_.phase == 3) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, pending_click_.button,
                                       pending_click_.x, pending_click_.y, 0.0f, 0.0f});
    }
    pending_click_ = PendingSyntheticClick{};
}

void SwitchInputFusion::flush_transient_inputs(std::vector<mv::MvInputEvent>& out) {
    clear_gauge_assist(out);
    cancel_pending_click(out);
    release_all_held_mouse(out);
    if (menu_touch_active_) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::TouchEnd, 0, 0,
                                       0.0f, 0.0f, 0.0f, 0.0f});
        menu_touch_active_ = false;
    }
    release_all_held_keys(out);
    pending_snap_hover_ = PendingSnapHover{};
    position_swap_touch_preview_ = false;
    tasukete_hold_frames_ = 0;
    tasukete_fired_ = false;
    menu_stick_dir_ = 0;
    menu_stick_accum_sec_ = 0.0f;
    menu_stick_suppressed_ = false;
    dialogue_skip_active_ = false;
    touch_suppressed_until_release_ = false;
    suppress_carried_on_next_update_ = true;
    nav_stick_latched_ = false;
    gauge_stick_latched_ = false;
    panel_hover_settle_frames_ = 0;
}

bool SwitchInputFusion::update_stick_pointer(float dt_sec, const platform::InputFrame& in,
                                             float speed_scale,
                                             std::vector<mv::MvInputEvent>& out) {
    const float mag = std::hypot(in.stick_lx, in.stick_ly);
    if (mag <= kStickDeadzone) return false;
    cancel_pending_click(out);
    const float norm = std::clamp((mag - kStickDeadzone) / (1.0f - kStickDeadzone), 0.0f, 1.0f);
    const float speed = kPointerSpeedPxPerSec * speed_scale;
    ptr_x_ = std::clamp(ptr_x_ + (in.stick_lx / mag) * norm * speed * dt_sec, kMinX, kMaxX);
    ptr_y_ = std::clamp(ptr_y_ + (in.stick_ly / mag) * norm * speed * dt_sec, kMinY, kMaxY);
    pointer_visible_ = true;
    snapped_target_id_ = 0;
    mode_ = InputFocusMode::VirtualPointer;
    emit_mouse_move(ptr_x_, ptr_y_, out);
    return true;
}

void SwitchInputFusion::release_all_held_mouse(std::vector<mv::MvInputEvent>& out) {
    if (left_mouse_held_) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                       left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
        left_mouse_held_ = false;
    }
    if (right_mouse_held_) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 2,
                                       right_mouse_x_, right_mouse_y_, 0.0f, 0.0f});
        right_mouse_held_ = false;
    }
    ring_holding_ = false;
    gamepad_drag_active_ = false;
    gamepad_drag_pic_id_ = 0;
    touch_direct_active_ = false;
}

void SwitchInputFusion::park_cursor_if_needed(std::vector<mv::MvInputEvent>& out) {
    pointer_visible_ = false;
    snapped_target_id_ = 0;
    pending_snap_hover_ = PendingSnapHover{};
    if (!cursor_parked_) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseMove, 0, 0,
                                       kParkedCursorCoord, kParkedCursorCoord, 0.0f, 0.0f});
        cursor_parked_ = true;
        has_sent_onscreen_mouse_ = false;
    }
}

void SwitchInputFusion::emit_mouse_move(float x, float y, std::vector<mv::MvInputEvent>& out) {
    const float cx = std::clamp(x, kMinX, kMaxX);
    const float cy = std::clamp(y, kMinY, kMaxY);
    out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseMove, 0, 0, cx, cy, 0.0f, 0.0f});
    cursor_parked_ = false;
    has_sent_onscreen_mouse_ = true;
    last_sent_mouse_x_ = cx;
    last_sent_mouse_y_ = cy;
}

void SwitchInputFusion::emit_mouse_click_1f(float x, float y, int button,
                                            std::vector<mv::MvInputEvent>& out) {
    const float cx = std::clamp(x, kMinX, kMaxX);
    const float cy = std::clamp(y, kMinY, kMaxY);
    emit_mouse_move(cx, cy, out);
    out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0, button, cx, cy, 0.0f, 0.0f});
    out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, button, cx, cy, 0.0f, 0.0f});
}

void SwitchInputFusion::emit_or_defer_pcc_click(float x, float y, int button,
                                                bool hover_ce_running,
                                                std::vector<mv::MvInputEvent>& out) {
    if (hover_ce_running) {
        start_synthetic_click(x, y, 0, button, false, true, out, true);
    } else {
        cancel_pending_click(out);
        emit_mouse_click_1f(x, y, button, out);
    }
}

void SwitchInputFusion::emit_neutral_right_click_clearing_hover(
    const mv::MvUiInputState& ui, std::vector<mv::MvInputEvent>& out) {
    // Ignore duplicate mid-flight B presses while a neutral hover-clear right-click is settling.
    if (pending_click_.active && pending_click_.button == 2 &&
        std::fabs(pending_click_.x - kNeutralRightClickX) <= 1.5f &&
        std::fabs(pending_click_.y - kNeutralRightClickY) <= 1.5f) {
        return;
    }
    const bool need_clear_hover =
        (snapped_target_id_ != 0) || pending_snap_hover_.active || pointer_visible_ ||
        !has_sent_onscreen_mouse_ ||
        std::fabs(last_sent_mouse_x_ - kNeutralRightClickX) > 1.5f ||
        std::fabs(last_sent_mouse_y_ - kNeutralRightClickY) > 1.5f;

    cancel_pending_click(out);
    snapped_target_id_ = 0;
    pointer_visible_ = false;
    pending_snap_hover_ = PendingSnapHover{};
    ptr_x_ = kNeutralRightClickX;
    ptr_y_ = kNeutralRightClickY;

    if (need_clear_hover) {
        // hover_frames=2 guarantees MouseMove(0,0) on tick N arms _outMouse, CE0011 clears
        // Sw[623]/Var[47] + EV185/EV044 clears Var[42]=0 on tick N+1, and MouseDown(2) on tick N+2
        // triggers CE0001/CE0129 cleanly to open RightPanelPage1 or cancel Sw[25].
        start_synthetic_click(kNeutralRightClickX, kNeutralRightClickY, 2, 2, false,
                              ui.is_hover_event_running, out, true);
    } else {
        emit_or_defer_pcc_click(kNeutralRightClickX, kNeutralRightClickY, 2,
                                ui.is_hover_event_running, out);
    }
}

void SwitchInputFusion::sync_and_click_focused(const mv::MvUiInputState& ui, int button,
                                               std::vector<mv::MvInputEvent>& out) {
    if (snapped_target_id_ != 0 && !pending_snap_hover_.active) {
        float tx = 0.0f, ty = 0.0f;
        if (find_target_center(ui, snapped_target_id_, tx, ty)) {
            ptr_x_ = std::clamp(tx, kMinX, kMaxX);
            ptr_y_ = std::clamp(ty, kMinY, kMaxY);
        }
        if (pending_click_.active && pending_click_.button == button &&
            std::hypot(pending_click_.x - ptr_x_, pending_click_.y - ptr_y_) <= 1.5f) {
            return;
        }
        const bool shifted =
            !has_sent_onscreen_mouse_ ||
            std::hypot(ptr_x_ - last_sent_mouse_x_, ptr_y_ - last_sent_mouse_y_) > 1.5f;
        if (shifted) {
            const bool is_placement = ui.is_position_swap || ui.is_call_heroine_placement;
            const bool is_non_pcc_spot =
                (snapped_target_id_ <= -100 && (ui.is_picture_input_disabled || is_placement));
            if (is_non_pcc_spot) {
                start_synthetic_click(ptr_x_, ptr_y_, 1, button, false, false, out, false);
            } else {
                start_synthetic_click(ptr_x_, ptr_y_, kTouchHoverSynthFrames, button, true,
                                      ui.is_hover_event_running, out, true);
            }
            return;
        }
    }
    emit_or_defer_pcc_click(ptr_x_, ptr_y_, button, ui.is_hover_event_running, out);
}

void SwitchInputFusion::emit_key_sync(std::uint64_t desired_mask,
                                      std::vector<mv::MvInputEvent>& out) {
    const std::uint64_t changed = desired_mask ^ prev_key_held_mask_;
    if (changed == 0u) return;
    for (const KeyMapEntry& e : kKeyTable) {
        if ((changed & e.bit) == 0u) continue;
        const bool now_down = (desired_mask & e.bit) != 0u;
        out.push_back(mv::MvInputEvent{
            now_down ? mv::MvInputEventKind::KeyDown : mv::MvInputEventKind::KeyUp,
            e.code, 0, 0.0f, 0.0f, 0.0f, 0.0f,
        });
    }
    prev_key_held_mask_ = desired_mask;
}

void SwitchInputFusion::begin_snap_hover(int target_id, float x, float y, bool click_after,
                                         std::vector<mv::MvInputEvent>& out,
                                         bool skip_neutral_break) {
    cancel_pending_click(out);
    const float cx = std::clamp(x, kMinX, kMaxX);
    const float cy = std::clamp(y, kMinY, kMaxY);
    const bool need_neutral_break =
        !skip_neutral_break && has_sent_onscreen_mouse_ &&
        (snapped_target_id_ != target_id ||
         std::hypot(cx - last_sent_mouse_x_, cy - last_sent_mouse_y_) > 4.0f);

    snapped_target_id_ = target_id;
    ptr_x_ = cx;
    ptr_y_ = cy;
    pointer_visible_ = false;
    mode_ = InputFocusMode::GamepadNav;

    if (need_neutral_break) {
        // Frame N: send MouseMove(0,0) so PictureCallCommon outFocus (trigger=5, CE0011, Var[47]=0)
        // finishes cleanly BEFORE target B fires onFocus (trigger=4, CE0010) on Frame N+1!
        emit_mouse_move(0.0f, 0.0f, out);
        pending_snap_hover_.active = true;
        pending_snap_hover_.target_id = target_id;
        pending_snap_hover_.target_x = cx;
        pending_snap_hover_.target_y = cy;
        pending_snap_hover_.click_after_arrive = click_after;
    } else {
        pending_snap_hover_ = PendingSnapHover{};
        emit_mouse_move(cx, cy, out);
        if (click_after) {
            emit_mouse_click_1f(cx, cy, 0, out);
        }
    }
}

bool SwitchInputFusion::cycle_skill_slot(const mv::MvUiInputState& ui,
                                         std::vector<mv::MvInputEvent>& out) {
    // Direct 5-slot bucket in left-to-right order (`-10` -> `-14`), zero sort overhead.
    std::array<const mv::MvInteractiveTarget*, 5> by_slot{};
    for (const auto& t : ui.targets) {
        if (t.id <= -10 && t.id >= -14 && (t.has_click || t.has_hover)) {
            const std::size_t idx = static_cast<std::size_t>(-10 - t.id);
            if (!by_slot[idx]) by_slot[idx] = &t;
        }
    }
    std::array<const mv::MvInteractiveTarget*, 5> slots{};
    std::size_t count = 0u;
    for (const mv::MvInteractiveTarget* ptr : by_slot) {
        if (ptr) slots[count++] = ptr;
    }
    if (count == 0u) return false;

    std::size_t next_idx = 0u;
    for (std::size_t i = 0u; i < count; ++i) {
        if (slots[i]->id == snapped_target_id_) {
            next_idx = (i + 1u) % count;
            break;
        }
    }
    const mv::MvInteractiveTarget* chosen = slots[next_idx];
    begin_snap_hover(chosen->id, chosen->hit_x(), chosen->hit_y(), false, out, false);
    return true;
}

bool SwitchInputFusion::snap_to_heroine_target(const mv::MvUiInputState& ui, bool prefer_hscene_ids,
                                               std::vector<mv::MvInputEvent>& out) {
    auto find_in_range = [&](int lo, int hi) noexcept -> const mv::MvInteractiveTarget* {
        const mv::MvInteractiveTarget* best = nullptr;
        float best_d = std::numeric_limits<float>::max();
        for (const auto& t : ui.targets) {
            if (t.id < lo || t.id > hi || (!t.has_click && !t.has_hover)) continue;
            const float cx = t.hit_x();
            const float cy = t.hit_y();
            const float d = std::hypot(cx - ptr_x_, cy - ptr_y_);
            if (d < best_d) {
                best_d = d;
                best = &t;
            }
        }
        return best;
    };

    const mv::MvInteractiveTarget* heroine = prefer_hscene_ids ? find_in_range(31, 34)
                                                             : find_in_range(20, 25);
    if (!heroine) {
        heroine = prefer_hscene_ids ? find_in_range(20, 25) : find_in_range(31, 34);
    }
    if (!heroine) return false;
    begin_snap_hover(heroine->id, heroine->hit_x(), heroine->hit_y(), false, out, false);
    return true;
}

void SwitchInputFusion::advance_pending_snap_hover(const mv::MvUiInputState& ui,
                                                   std::vector<mv::MvInputEvent>& out) {
    if (!pending_snap_hover_.active) return;
    PendingSnapHover p = pending_snap_hover_;
    pending_snap_hover_ = PendingSnapHover{};
    float tx = 0.0f, ty = 0.0f;
    if (p.target_id != 0 && find_target_center(ui, p.target_id, tx, ty)) {
        p.target_x = std::clamp(tx, kMinX, kMaxX);
        p.target_y = std::clamp(ty, kMinY, kMaxY);
        if (snapped_target_id_ == p.target_id) {
            ptr_x_ = p.target_x;
            ptr_y_ = p.target_y;
        }
    }
    if (p.click_after_arrive) {
        emit_or_defer_pcc_click(p.target_x, p.target_y, 0, ui.is_hover_event_running, out);
    } else {
        emit_mouse_move(p.target_x, p.target_y, out);
    }
}

void SwitchInputFusion::start_synthetic_click(float x, float y, int hover_frames, int button,
                                              bool neutral_break, bool hover_ce_running,
                                              std::vector<mv::MvInputEvent>& out,
                                              bool wait_hover_ce) {
    cancel_pending_click(out);
    const float cx = std::clamp(x, kMinX, kMaxX);
    const float cy = std::clamp(y, kMinY, kMaxY);
    pending_click_.active = true;
    pending_click_.button = button;
    pending_click_.x = cx;
    pending_click_.y = cy;
    pending_click_.hover_frames_left = std::max(0, hover_frames);
    pending_click_.wait_hover_ce = wait_hover_ce;
    pending_click_.hover_wait_cap = wait_hover_ce ? kMaxHoverCeWaitFrames : 0;

    if (neutral_break && has_sent_onscreen_mouse_) {
        pending_click_.phase = 0;
        emit_mouse_move(0.0f, 0.0f, out);
    } else if (pending_click_.hover_frames_left > 0) {
        pending_click_.phase = 1;
        emit_mouse_move(cx, cy, out);
    } else if (wait_hover_ce && hover_ce_running && pending_click_.hover_wait_cap > 0) {
        pending_click_.phase = 1;
        if (!has_sent_onscreen_mouse_ ||
            std::hypot(cx - last_sent_mouse_x_, cy - last_sent_mouse_y_) > 1.0f) {
            emit_mouse_move(cx, cy, out);
        }
    } else {
        emit_mouse_move(cx, cy, out);
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0, button,
                                       cx, cy, 0.0f, 0.0f});
        pending_click_.phase = 3;
    }
}

void SwitchInputFusion::advance_pending_click(bool hover_ce_running,
                                              std::vector<mv::MvInputEvent>& out) {
    if (!pending_click_.active) return;
    if (pending_click_.phase == 0) {
        emit_mouse_move(pending_click_.x, pending_click_.y, out);
        if (pending_click_.hover_frames_left > 0 ||
            (pending_click_.wait_hover_ce && hover_ce_running &&
             pending_click_.hover_wait_cap > 0)) {
            pending_click_.phase = 1;
        } else {
            out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0,
                                           pending_click_.button,
                                           pending_click_.x, pending_click_.y, 0.0f, 0.0f});
            pending_click_.phase = 3;
        }
        return;
    }
    if (pending_click_.phase == 1) {
        // Do not re-emit MouseMove(x, y) while hovering (eliminates trigger=11 CE0164 spam).
        if (pending_click_.hover_frames_left > 0) {
            --pending_click_.hover_frames_left;
            if (pending_click_.hover_frames_left > 0) {
                return;
            }
        }
        if (pending_click_.wait_hover_ce && hover_ce_running &&
            pending_click_.hover_wait_cap > 0) {
            --pending_click_.hover_wait_cap;
            return;
        }
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0,
                                       pending_click_.button,
                                       pending_click_.x, pending_click_.y, 0.0f, 0.0f});
        pending_click_.phase = 3;
        return;
    }
    out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, pending_click_.button,
                                   pending_click_.x, pending_click_.y, 0.0f, 0.0f});
    pending_click_ = PendingSyntheticClick{};
}

bool SwitchInputFusion::snap_dpad_to_target(float dx, float dy, const mv::MvUiInputState& ui,
                                            std::vector<mv::MvInputEvent>& out) {
    if (ui.targets.empty()) return false;

    const bool is_placement = ui.is_position_swap || ui.is_call_heroine_placement;

    // In normal HSceneGauge (unfocused & no pointer visible), prioritize snapping straight to the
    // merged active H-scene couple instead of jumping to clothes/skill buttons or inferring from
    // neutral pointer coordinates.
    if (snapped_target_id_ == 0 && !pointer_visible_ &&
        ui.gameplay_mode == mv::MvGameplayMode::HSceneGauge &&
        !ui.is_position_swap && !ui.is_skill_following) {
        if (const mv::MvInteractiveTarget* couple = find_active_couple_target(ui)) {
            begin_snap_hover(couple->id, couple->hit_x(), couple->hit_y(), false, out, false);
            return true;
        }
    }

    const mv::MvInteractiveTarget* current = nullptr;
    bool inferred_from_pointer = false;
    for (const auto& t : ui.targets) {
        if (t.id == snapped_target_id_) {
            current = &t;
            break;
        }
    }

    if (!current) {
        // If (ptr_x_, ptr_y_) is already inside a target rect (e.g. Miyuki's current spot pos 43
        // right after entering Sw[78] position swap), treat the smallest containing target as
        // `current` so the very first D-pad press steps immediately in (dx, dy)!
        float best_area = std::numeric_limits<float>::max();
        for (const auto& t : ui.targets) {
            if (!t.has_click && !t.has_hover) continue;
            if (ptr_x_ >= t.rect.x && ptr_x_ <= t.rect.x + t.rect.w &&
                ptr_y_ >= t.rect.y && ptr_y_ <= t.rect.y + t.rect.h) {
                const float area = t.rect.w * t.rect.h;
                if (area < best_area) {
                    best_area = area;
                    current = &t;
                    inferred_from_pointer = true;
                }
            }
        }
    }

    if (!current) {
        // Pick target closest to current pointer (or stage center if pointer never moved)
        float best_d = std::numeric_limits<float>::max();
        const mv::MvInteractiveTarget* best = nullptr;
        for (const auto& t : ui.targets) {
            if (!t.has_click && !t.has_hover) continue;
            const float cx = t.hit_x();
            const float cy = t.hit_y();
            const float d = std::hypot(cx - ptr_x_, cy - ptr_y_);
            if (d < best_d) {
                best_d = d;
                best = &t;
            }
        }
        if (!best) return false;
        const bool skip_neutral =
            (best->id <= -100 && (ui.is_picture_input_disabled || is_placement));
        begin_snap_hover(best->id, best->hit_x(), best->hit_y(), false, out, skip_neutral);
        return true;
    }

    const float cur_x = current->hit_x();
    const float cur_y = current->hit_y();
    const mv::MvInteractiveTarget* best = nullptr;
    float best_score = std::numeric_limits<float>::max();

    for (const auto& t : ui.targets) {
        if (t.id == current->id || (!t.has_click && !t.has_hover)) continue;
        const float tx = t.hit_x();
        const float ty = t.hit_y();
        const float vx = tx - cur_x;
        const float vy = ty - cur_y;
        const float forward = vx * dx + vy * dy;
        if (forward <= 6.0f) continue;
        const float perp = std::fabs(vx * (-dy) + vy * dx);
        const float score = forward + perp * 2.2f;
        if (score < best_score) {
            best_score = score;
            best = &t;
        }
    }

    if (!best) {
        // Wrap around along primary axis so cycling never gets stuck at an edge
        float min_proj = std::numeric_limits<float>::max();
        for (const auto& t : ui.targets) {
            if (t.id == current->id || (!t.has_click && !t.has_hover)) continue;
            const float tx = t.hit_x();
            const float ty = t.hit_y();
            const float proj = tx * dx + ty * dy;
            if (proj < min_proj) {
                min_proj = proj;
                best = &t;
            }
        }
    }
    if (!best && inferred_from_pointer) {
        best = current;
    }
    if (!best) return false;

    const bool skip_neutral =
        (best->id <= -100 && (ui.is_picture_input_disabled || is_placement));
    begin_snap_hover(best->id, best->hit_x(), best->hit_y(), false, out, skip_neutral);
    return true;
}

void SwitchInputFusion::clear_gauge_assist(std::vector<mv::MvInputEvent>& out) {
    if (gauge_assist_holding_ && left_mouse_held_) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                       left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
        left_mouse_held_ = false;
    }
    gauge_assist_active_ = false;
    gauge_assist_target_tier_ = 0;
    gauge_assist_holding_ = false;
    gauge_submit_when_arrived_ = false;
    gauge_submit_timeout_frames_ = 0;
    gauge_arrived_settle_frames_ = 0;
}

void SwitchInputFusion::update_gauge_assist(const mv::MvUiInputState& ui,
                                            const platform::InputFrame& in,
                                            bool is_math_drill,
                                            std::vector<mv::MvInputEvent>& out) {
    pointer_visible_ = false;
    snapped_target_id_ = 0;
    mode_ = InputFocusMode::GamepadNav;

    const bool manual_zr = (in.buttons_held & Btn::ZR) != 0u;
    const bool manual_zr_down = (in.buttons_down & Btn::ZR) != 0u;

    // Seamless instant yield to manual ZR hold!
    if (manual_zr || manual_zr_down) {
        if (gauge_assist_active_) {
            gauge_assist_active_ = false;
            gauge_assist_holding_ = false;
            gauge_submit_when_arrived_ = false;
        }
        if (!left_mouse_held_) {
            left_mouse_held_ = true;
            left_mouse_x_ = kNeutralStageX;
            left_mouse_y_ = kNeutralStageY;
            emit_mouse_move(left_mouse_x_, left_mouse_y_, out);
            out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0, 0,
                                           left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
        }
    } else if (!gauge_assist_active_ && left_mouse_held_) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                       left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
        left_mouse_held_ = false;
    }

    // D-pad Up/Down or vertical Left Stick with 0.45 / 0.20 hysteresis steps target tier.
    int step = 0;
    if ((in.buttons_down & Btn::Up) != 0u) step = +1;
    else if ((in.buttons_down & Btn::Down) != 0u) step = -1;
    else {
        if (!gauge_stick_latched_) {
            if (in.stick_ly <= -0.45f) { step = +1; gauge_stick_latched_ = true; }
            else if (in.stick_ly >= 0.45f) { step = -1; gauge_stick_latched_ = true; }
        } else if (std::fabs(in.stick_ly) <= 0.20f) {
            gauge_stick_latched_ = false;
        }
    }

    const int min_tier = is_math_drill ? 1 : 0;
    const int max_tier = 3;
    if (step != 0 && !manual_zr) {
        if (!gauge_assist_active_) {
            gauge_assist_active_ = true;
            gauge_assist_target_tier_ = std::clamp(ui.gauge_level, 0, max_tier);
        }
        gauge_assist_target_tier_ =
            std::clamp(gauge_assist_target_tier_ + step, min_tier, max_tier);
        gauge_arrived_settle_frames_ = 0;

        // Dishwash: if Sw[5] LOCK is currently ON when player requests a different tier,
        // emit 1 right-click to unlock so the closed-loop pulse can move the bar.
        if (!is_math_drill && ui.is_gauge_locked) {
            emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out);
        }
    }

    // Closed-loop controller: reads ONLY Var[180] (ui.gauge_bar_y) & Var[178] (ui.gauge_level)
    // and pulses standard MouseDown(0)/MouseUp(0) with hysteresis (ZERO game variable mutation!).
    if (gauge_assist_active_ && !manual_zr) {
        if (gauge_assist_target_tier_ == 0) {
            // Tier 0 (Dishwash rest): simply release left-click so bar drops to 350.
            gauge_assist_holding_ = false;
        } else {
            const int target_y = kGaugeTierY[gauge_assist_target_tier_];
            const int cur_y = ui.gauge_bar_y; // 350=bottom .. 196=top
            // Higher tier = smaller Y; holding left-click decreases Y.
            if (!gauge_assist_holding_) {
                if (cur_y > target_y + kGaugeHysteresisPx || ui.gauge_level < gauge_assist_target_tier_) {
                    gauge_assist_holding_ = true;
                }
            } else {
                if (cur_y < target_y - kGaugeHysteresisPx && ui.gauge_level >= gauge_assist_target_tier_) {
                    gauge_assist_holding_ = false;
                }
            }
        }

        if (gauge_assist_holding_ && !left_mouse_held_) {
            left_mouse_held_ = true;
            left_mouse_x_ = kNeutralStageX;
            left_mouse_y_ = kNeutralStageY;
            emit_mouse_move(left_mouse_x_, left_mouse_y_, out);
            out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0, 0,
                                           left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
        } else if (!gauge_assist_holding_ && left_mouse_held_) {
            out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                           left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
            left_mouse_held_ = false;
        }

        // Track 2-frame settle at target tier for MathDrill arrival-latch submit.
        if (ui.gauge_level == gauge_assist_target_tier_) {
            ++gauge_arrived_settle_frames_;
        } else {
            gauge_arrived_settle_frames_ = 0;
        }
    }

    if (is_math_drill) {
        // MathDrill submit: A / B / ZL -> Right-Click (EV02 TouchInput.isCancelled()).
        // Note: does NOT release held ZR/MouseDown(0) so bar never drops mid-submit!
        const bool submit_pressed =
            ((in.buttons_down & (Btn::A | Btn::B | Btn::ZL | Btn::X)) != 0u);
        if (submit_pressed) {
            if (gauge_assist_active_ && gauge_arrived_settle_frames_ < 2) {
                gauge_submit_when_arrived_ = true;
                gauge_submit_timeout_frames_ = 120;
            } else {
                emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out);
                gauge_submit_when_arrived_ = false;
            }
        }
        if (gauge_submit_when_arrived_) {
            if (gauge_arrived_settle_frames_ >= 2 || --gauge_submit_timeout_frames_ <= 0) {
                emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out);
                gauge_submit_when_arrived_ = false;
                gauge_submit_timeout_frames_ = 0;
            }
        }
    } else {
        // Dishwash: ZL / B toggles Sw[5] LOCK via Right-Click (CE0129).
        if ((in.buttons_down & (Btn::ZL | Btn::B)) != 0u) {
            // Stop closed-loop pulsing when manually locking so bar stays cleanly locked
            if (!ui.is_gauge_locked && gauge_assist_active_) {
                clear_gauge_assist(out);
            }
            emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out);
        }
    }
}

void SwitchInputFusion::update_right_panel_grid(bool page2, const platform::InputFrame& in,
                                                std::vector<mv::MvInputEvent>& out) {
    pointer_visible_ = false;
    snapped_target_id_ = 0;
    mode_ = InputFocusMode::GamepadNav;

    const int n_rows = page2 ? 7 : 5;
    const int n_total = page2 ? static_cast<int>(kRightPanel2Pts.size())
                              : static_cast<int>(kRightPanel1Pts.size());
    panel_idx_ = std::clamp(panel_idx_, 0, n_total - 1);

    int dx = 0, dy = 0;
    if ((in.buttons_down & Btn::Left) != 0u) dx = -1;
    else if ((in.buttons_down & Btn::Right) != 0u) dx = +1;
    if ((in.buttons_down & Btn::Up) != 0u) dy = -1;
    else if ((in.buttons_down & Btn::Down) != 0u) dy = +1;
    if (dx == 0 && dy == 0) {
        if (!nav_stick_latched_) {
            if (in.stick_lx <= -0.5f) { dx = -1; nav_stick_latched_ = true; }
            else if (in.stick_lx >= 0.5f) { dx = +1; nav_stick_latched_ = true; }
            else if (in.stick_ly <= -0.5f) { dy = -1; nav_stick_latched_ = true; }
            else if (in.stick_ly >= 0.5f) { dy = +1; nav_stick_latched_ = true; }
        } else if (std::hypot(in.stick_lx, in.stick_ly) <= 0.22f) {
            nav_stick_latched_ = false;
        }
    }

    bool moved = false;
    if (dy != 0) {
        if (panel_idx_ < n_rows) {
            const int next = panel_idx_ + dy;
            if (next < 0) panel_idx_ = n_total - 4; // Wrap to bottom icon row
            else if (next >= n_rows) panel_idx_ = n_rows; // Enter icon grid col 0
            else panel_idx_ = next;
        } else {
            const int grid_off = panel_idx_ - n_rows;
            const int gr = grid_off / 4;
            const int gc = grid_off % 4;
            const int max_gr = (n_total - n_rows) / 4 - 1;
            if (dy < 0) {
                panel_idx_ = (gr > 0) ? (n_rows + (gr - 1) * 4 + gc) : (n_rows - 1);
            } else {
                panel_idx_ = (gr < max_gr) ? (n_rows + (gr + 1) * 4 + gc) : 0;
            }
        }
        moved = true;
    } else if (dx != 0 && panel_idx_ >= n_rows) {
        const int grid_off = panel_idx_ - n_rows;
        const int gr = grid_off / 4;
        const int gc = (grid_off % 4 + dx + 4) % 4;
        panel_idx_ = n_rows + gr * 4 + gc;
        moved = true;
    }

    const Pt2 pt = page2 ? kRightPanel2Pts[static_cast<std::size_t>(panel_idx_)]
                         : kRightPanel1Pts[static_cast<std::size_t>(panel_idx_)];
    const bool cursor_moved = moved || !has_sent_onscreen_mouse_ ||
        std::hypot(pt.x - last_sent_mouse_x_, pt.y - last_sent_mouse_y_) > 2.0f;

    if (cursor_moved) {
        panel_hover_settle_frames_ = 2;
    } else if (panel_hover_settle_frames_ > 0) {
        --panel_hover_settle_frames_;
    }

    if ((in.buttons_down & Btn::A) != 0u) {
        if (cursor_moved) {
            // Defeat Map010 RightPanel event-order & 2-frame EV008 code-119 cadence
            // (EV008 < EV009 < EV014): wait 2 hover ticks before MouseDown fires on the new slot.
            ptr_x_ = pt.x;
            ptr_y_ = pt.y;
            start_synthetic_click(pt.x, pt.y, 2, 0, false, false, out, false);
            panel_hover_settle_frames_ = 0;
        } else if (panel_hover_settle_frames_ > 0) {
            ptr_x_ = pt.x;
            ptr_y_ = pt.y;
            start_synthetic_click(pt.x, pt.y, panel_hover_settle_frames_, 0, false, false, out,
                                  false);
            panel_hover_settle_frames_ = 0;
        } else {
            emit_mouse_click_1f(pt.x, pt.y, 0, out);
        }
    } else if ((in.buttons_down & (Btn::B | Btn::Y | Btn::R)) != 0u) {
        cancel_pending_click(out);
        ptr_x_ = kNeutralRightClickX;
        ptr_y_ = kNeutralRightClickY;
        emit_mouse_click_1f(kNeutralRightClickX, kNeutralRightClickY, 2, out);
        panel_idx_ = 0;
        panel_hover_settle_frames_ = 0;
    } else if (cursor_moved) {
        cancel_pending_click(out);
        ptr_x_ = pt.x;
        ptr_y_ = pt.y;
        emit_mouse_move(pt.x, pt.y, out);
    }
}

void SwitchInputFusion::update_waiter_serve(const platform::InputFrame& in,
                                            std::vector<mv::MvInputEvent>& out) {
    pointer_visible_ = false;
    snapped_target_id_ = 0;
    mode_ = InputFocusMode::GamepadNav;

    int step = 0;
    if ((in.buttons_down & (Btn::Left | Btn::L)) != 0u) step = -1;
    else if ((in.buttons_down & (Btn::Right | Btn::R)) != 0u) step = +1;
    else if (!nav_stick_latched_) {
        if (in.stick_lx <= -0.45f) { step = -1; nav_stick_latched_ = true; }
        else if (in.stick_lx >= 0.45f) { step = +1; nav_stick_latched_ = true; }
    } else if (std::fabs(in.stick_lx) <= 0.20f) {
        nav_stick_latched_ = false;
    }

    if (step != 0) {
        waiter_lane_ = std::clamp(waiter_lane_ + step, 0, 3);
    }
    const float lx = kWaiterLaneX[static_cast<std::size_t>(waiter_lane_)];
    if (step != 0 || !has_sent_onscreen_mouse_ || std::fabs(lx - last_sent_mouse_x_) > 2.0f) {
        ptr_x_ = lx;
        ptr_y_ = 200.0f;
        emit_mouse_move(lx, 200.0f, out);
    }

    if ((in.buttons_down & (Btn::A | Btn::ZR)) != 0u) {
        emit_mouse_click_1f(lx, 200.0f, 0, out);
    } else if ((in.buttons_down & (Btn::B | Btn::ZL | Btn::X)) != 0u) {
        emit_mouse_click_1f(lx, 200.0f, 2, out);
    }
}

void SwitchInputFusion::update_ring_toss(const platform::InputFrame& in,
                                         std::vector<mv::MvInputEvent>& out) {
    pointer_visible_ = false;
    snapped_target_id_ = 0;
    mode_ = InputFocusMode::GamepadNav;

    const bool hold_btn = ((in.buttons_held & (Btn::A | Btn::ZR)) != 0u);
    const bool down_btn = ((in.buttons_down & (Btn::A | Btn::ZR)) != 0u);

    // Lock peg selection while player is holding power gauge (>=24f isLongPressed -> isReleased).
    if (!ring_holding_ && !hold_btn) {
        int dx = 0, dy = 0;
        if ((in.buttons_down & Btn::Left) != 0u) dx = -1;
        else if ((in.buttons_down & Btn::Right) != 0u) dx = +1;
        if ((in.buttons_down & Btn::Up) != 0u) dy = -1;
        else if ((in.buttons_down & Btn::Down) != 0u) dy = +1;
        if (dx == 0 && dy == 0) {
            if (!nav_stick_latched_) {
                if (in.stick_lx <= -0.45f) { dx = -1; nav_stick_latched_ = true; }
                else if (in.stick_lx >= 0.45f) { dx = +1; nav_stick_latched_ = true; }
                else if (in.stick_ly <= -0.45f) { dy = -1; nav_stick_latched_ = true; }
                else if (in.stick_ly >= 0.45f) { dy = +1; nav_stick_latched_ = true; }
            } else if (std::hypot(in.stick_lx, in.stick_ly) <= 0.22f) {
                nav_stick_latched_ = false;
            }
        }
        int row = ring_peg_idx_ / 3;
        int col = ring_peg_idx_ % 3;
        if (dx != 0) col = std::clamp(col + dx, 0, 2);
        if (dy != 0) row = std::clamp(row + dy, 0, 2);
        ring_peg_idx_ = row * 3 + col;
    }

    const Pt2 peg = kRingPegCenters[static_cast<std::size_t>(std::clamp(ring_peg_idx_, 0, 8))];
    if (!has_sent_onscreen_mouse_ ||
        std::hypot(peg.x - last_sent_mouse_x_, peg.y - last_sent_mouse_y_) > 1.5f) {
        ptr_x_ = peg.x;
        ptr_y_ = peg.y;
        emit_mouse_move(peg.x, peg.y, out);
    }

    if ((hold_btn || down_btn) && !left_mouse_held_) {
        ring_holding_ = true;
        left_mouse_held_ = true;
        left_mouse_x_ = peg.x;
        left_mouse_y_ = peg.y;
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0, 0,
                                       peg.x, peg.y, 0.0f, 0.0f});
    } else if (!hold_btn && left_mouse_held_) {
        ring_holding_ = false;
        left_mouse_held_ = false;
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                       left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
    }
}

void SwitchInputFusion::update_shooting_gallery(float dt_sec, const platform::InputFrame& in,
                                                std::vector<mv::MvInputEvent>& out) {
    // Map157 draws its own crosshair `Pic #97` at (Var[39], Var[40]); hide extra software cursor.
    pointer_visible_ = false;
    snapped_target_id_ = 0;
    mode_ = InputFocusMode::GamepadNav;

    // A2 locked: D-pad jumps across the 2x5 target grid landing inside target body (non-auto-headshot).
    int dx = 0, dy = 0;
    if ((in.buttons_down & Btn::Left) != 0u) dx = -1;
    else if ((in.buttons_down & Btn::Right) != 0u) dx = +1;
    if ((in.buttons_down & Btn::Up) != 0u) dy = -1;
    else if ((in.buttons_down & Btn::Down) != 0u) dy = +1;

    bool moved = false;
    if (dx != 0 || dy != 0) {
        int row = shoot_grid_idx_ / 5;
        int col = shoot_grid_idx_ % 5;
        if (dx != 0) col = (col + dx + 5) % 5;
        if (dy != 0) row = (row + dy + 2) % 2;
        shoot_grid_idx_ = row * 5 + col;
        const Pt2 pt = kShootJumpPoints[static_cast<std::size_t>(shoot_grid_idx_)];
        ptr_x_ = pt.x;
        ptr_y_ = pt.y;
        moved = true;
    }

    // Left stick free aiming with automatic 0.45x precision dampening inside any of the 10 target bodies.
    const float mag = std::hypot(in.stick_lx, in.stick_ly);
    if (mag > kStickDeadzone) {
        const float norm = std::clamp((mag - kStickDeadzone) / (1.0f - kStickDeadzone), 0.0f, 1.0f);
        const float speed = kPointerSpeedPxPerSec *
                            (is_inside_shooting_target(ptr_x_, ptr_y_) ? kShootTargetDampScale : 1.0f);
        ptr_x_ = std::clamp(ptr_x_ + (in.stick_lx / mag) * norm * speed * dt_sec, kMinX, kMaxX);
        ptr_y_ = std::clamp(ptr_y_ + (in.stick_ly / mag) * norm * speed * dt_sec, kMinY, kMaxY);
        moved = true;
    }

    if (moved || !has_sent_onscreen_mouse_) {
        emit_mouse_move(ptr_x_, ptr_y_, out);
    }

    if ((in.buttons_down & (Btn::A | Btn::ZR)) != 0u) {
        emit_mouse_click_1f(ptr_x_, ptr_y_, 0, out);
    }
}

void SwitchInputFusion::update_sleep_drag(float dt_sec, const mv::MvUiInputState& ui,
                                          const platform::InputFrame& in,
                                          std::vector<mv::MvInputEvent>& out) {
    // 1. L/R or right-stick Y scrolls upper/lower body (Map018..020 EV03 TouchInput.wheelY)
    if ((in.buttons_down & Btn::L) != 0u) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0, ptr_x_, ptr_y_, 0.0f, -120.0f});
    } else if ((in.buttons_down & Btn::R) != 0u) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0, ptr_x_, ptr_y_, 0.0f, 120.0f});
    } else if (std::fabs(in.stick_ry) > 0.45f) {
        wheel_accum_sec_ += dt_sec;
        if (wheel_accum_sec_ >= kWheelRepeatIntervalSec) {
            wheel_accum_sec_ = 0.0f;
            const float wy = (in.stick_ry < 0.0f) ? -120.0f : 120.0f;
            out.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0, ptr_x_, ptr_y_, 0.0f, wy});
        }
    } else {
        wheel_accum_sec_ = kWheelRepeatIntervalSec;
    }

    // 2. Gamepad PictureDrag grab (`Y` toggle or hold `ZR`) on active `drag_targets` (Pic #61..63)
    const bool y_down = (in.buttons_down & Btn::Y) != 0u;
    const bool zr_held = (in.buttons_held & Btn::ZR) != 0u;
    const bool zr_down = (in.buttons_down & Btn::ZR) != 0u;
    bool just_grabbed_drag = false;

    if (gamepad_drag_active_) {
        if (y_down || (!zr_held && !((in.buttons_held & Btn::Y) != 0u) && gamepad_drag_pic_id_ < 0)) {
            // End drag cleanly on Y toggle or ZR release
            if (left_mouse_held_) {
                out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                               ptr_x_, ptr_y_, 0.0f, 0.0f});
                left_mouse_held_ = false;
            }
            gamepad_drag_active_ = false;
            gamepad_drag_pic_id_ = 0;
        }
    } else if ((y_down || zr_down) && !ui.drag_targets.empty()) {
        // Pick drag target under cursor, else nearest active drag target
        const mv::MvDragTarget* chosen = nullptr;
        float best_d = std::numeric_limits<float>::max();
        for (const auto& dt : ui.drag_targets) {
            if (ptr_x_ >= dt.rect.x && ptr_x_ <= dt.rect.x + dt.rect.w &&
                ptr_y_ >= dt.rect.y && ptr_y_ <= dt.rect.y + dt.rect.h) {
                chosen = &dt;
                break;
            }
            const float cx = dt.rect.x + dt.rect.w * 0.5f;
            const float cy = dt.rect.y + dt.rect.h * 0.5f;
            const float d = std::hypot(cx - ptr_x_, cy - ptr_y_);
            if (d < best_d) {
                best_d = d;
                chosen = &dt;
            }
        }
        if (chosen) {
            ptr_x_ = chosen->rect.x + chosen->rect.w * 0.5f;
            ptr_y_ = chosen->rect.y + chosen->rect.h * 0.5f;
            pointer_visible_ = true;
            snapped_target_id_ = 0;
            mode_ = InputFocusMode::VirtualPointer;
            emit_mouse_move(ptr_x_, ptr_y_, out);
            out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0, 0,
                                           ptr_x_, ptr_y_, 0.0f, 0.0f});
            left_mouse_held_ = true;
            left_mouse_x_ = ptr_x_;
            left_mouse_y_ = ptr_y_;
            gamepad_drag_active_ = true;
            // Positive ID = Y-toggle mode, Negative ID = ZR-hold mode
            gamepad_drag_pic_id_ = zr_down ? -chosen->picture_id : chosen->picture_id;
            just_grabbed_drag = true;
        }
    }

    if (gamepad_drag_active_) {
        const mv::MvDragTarget* active_dt = nullptr;
        const int want_id = std::abs(gamepad_drag_pic_id_);
        for (const auto& dt : ui.drag_targets) {
            if (dt.picture_id == want_id) { active_dt = &dt; break; }
        }
        if (!active_dt && !just_grabbed_drag) {
            // Game ended/erased the dragged picture (e.g. CE0400/wake-up): auto-clear drag state
            // and fall through so D-pad / stick / A / B remain immediately responsive.
            release_all_held_mouse(out);
        } else {
            const bool allow_x = active_dt ? active_dt->allow_x : true;
            const bool allow_y = active_dt ? active_dt->allow_y : true;
            const float mag = std::hypot(in.stick_lx, in.stick_ly);
            if (mag > kStickDeadzone) {
                const float norm = std::clamp((mag - kStickDeadzone) / (1.0f - kStickDeadzone), 0.0f, 1.0f);
                if (allow_x) ptr_x_ = std::clamp(ptr_x_ + (in.stick_lx / mag) * norm * kPointerSpeedPxPerSec * dt_sec, kMinX, kMaxX);
                if (allow_y) ptr_y_ = std::clamp(ptr_y_ + (in.stick_ly / mag) * norm * kPointerSpeedPxPerSec * dt_sec, kMinY, kMaxY);
                left_mouse_x_ = ptr_x_;
                left_mouse_y_ = ptr_y_;
                emit_mouse_move(ptr_x_, ptr_y_, out);
            }
            if ((in.buttons_down & Btn::B) != 0u) {
                release_all_held_mouse(out);
                emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out);
            }
            return;
        }
    }

    // 3. Normal Sleep interactive buttons (Pic #13..34): D-pad snap, left stick, A click, B emergency stop (CE0400)
    (void)update_stick_pointer(dt_sec, in, 1.0f, out);

    float dx = 0.0f, dy = 0.0f;
    if ((in.buttons_down & Btn::Left) != 0u) dx = -1.0f;
    else if ((in.buttons_down & Btn::Right) != 0u) dx = 1.0f;
    if ((in.buttons_down & Btn::Up) != 0u) dy = -1.0f;
    else if ((in.buttons_down & Btn::Down) != 0u) dy = 1.0f;
    if (dx != 0.0f || dy != 0.0f) {
        (void)snap_dpad_to_target(dx, dy, ui, out);
    }

    if ((in.buttons_down & Btn::A) != 0u) {
        if (pending_snap_hover_.active) {
            pending_snap_hover_.click_after_arrive = true;
        } else if (snapped_target_id_ != 0 || pointer_visible_) {
            sync_and_click_focused(ui, 0, out);
        } else if (!ui.targets.empty()) {
            const auto& t = ui.targets.front();
            begin_snap_hover(t.id, t.hit_x(), t.hit_y(), false, out);
        } else {
            emit_or_defer_pcc_click(ptr_x_, ptr_y_, 0, ui.is_hover_event_running, out);
        }
    } else if ((in.buttons_down & Btn::B) != 0u) {
        emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out);
    }
}

void SwitchInputFusion::update_hscene(float dt_sec, const mv::MvUiInputState& ui,
                                      const platform::InputFrame& in,
                                      std::vector<mv::MvInputEvent>& out) {
    // A3 LOCKED H-Scene controls (with Sw[78] position-swap isolation & Bug 3 skill UX):
    //   Sw[78] (`ui.is_position_swap`): ONLY D-pad / Left Stick (live blue silhouette Pic #97),
    //     A confirm, B cancel (ZR/X/L/R/ZL disabled so mouse never jumps to neutral and erases Pic #97!).
    //   Normal H-Scene (`!ui.is_position_swap`):
    //     ZR hold -> MouseDown(0) neutral point (gauge speed)
    //     ZL tap  -> Right-Click (LOCK Sw[5])
    //     L / R   -> Wheel(-120 / +120) skill-holder tab switch (ONLY when `ui.can_switch_skill_tab`)
    //     Y tap   -> Quick-focus / cycle usable skill slots `-10..-14` (when `!ui.is_skill_following`)
    //     X hold  -> KeyDown(13) ('ok' -> Cum CE0120:17, strictly separate from A!)
    //     A tap   -> Left-Click on snapped/pointed skill/character (NEVER triggers Cum!)
    //     B tap   -> Right-Click (cancel Sw[25] skill / lock toggle)
    std::uint64_t want_keys = 0u;
    if (!ui.is_position_swap &&
        ((in.buttons_held & Btn::X) != 0u || (in.buttons_down & Btn::X) != 0u)) {
        want_keys |= kKeyOk;
    }
    emit_key_sync(want_keys, out);

    if (!ui.is_position_swap && ui.can_switch_skill_tab) {
        if ((in.buttons_down & Btn::L) != 0u) {
            cancel_pending_click(out);
            if (snapped_target_id_ <= -10 && snapped_target_id_ >= -14) {
                ptr_x_ = 195.0f;
                ptr_y_ = 378.0f;
                snapped_target_id_ = -10;
                emit_mouse_move(ptr_x_, ptr_y_, out);
            }
            out.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0, ptr_x_, ptr_y_, 0.0f, -120.0f});
        } else if ((in.buttons_down & Btn::R) != 0u) {
            cancel_pending_click(out);
            if (snapped_target_id_ <= -10 && snapped_target_id_ >= -14) {
                ptr_x_ = 195.0f;
                ptr_y_ = 378.0f;
                snapped_target_id_ = -10;
                emit_mouse_move(ptr_x_, ptr_y_, out);
            }
            out.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0, ptr_x_, ptr_y_, 0.0f, 120.0f});
        }
    }

    const bool zr_held = !ui.is_position_swap &&
                         ((in.buttons_held & Btn::ZR) != 0u || (in.buttons_down & Btn::ZR) != 0u);
    if (zr_held && pending_click_.active && pending_click_.button == 0) {
        cancel_pending_click(out);
    }
    if (zr_held && !left_mouse_held_) {
        left_mouse_held_ = true;
        left_mouse_x_ = kNeutralStageX;
        left_mouse_y_ = kNeutralStageY;
        emit_mouse_move(left_mouse_x_, left_mouse_y_, out);
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0, 0,
                                       left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
    } else if (!zr_held && left_mouse_held_) {
        out.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                       left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
        left_mouse_held_ = false;
    }

    const std::uint64_t rc_mask = ui.is_position_swap ? Btn::B : (Btn::ZL | Btn::B);
    if ((in.buttons_down & rc_mask) != 0u) {
        if (ui.is_skill_following && !ui.is_position_swap) {
            emit_neutral_right_click_clearing_hover(ui, out);
        } else {
            cancel_pending_click(out);
            if (ui.is_position_swap) {
                snapped_target_id_ = 0;
                pointer_visible_ = false;
                pending_snap_hover_ = PendingSnapHover{};
                ptr_x_ = kNeutralRightClickX;
                ptr_y_ = kNeutralRightClickY;
            }
            emit_mouse_click_1f(kNeutralRightClickX, kNeutralRightClickY, 2, out);
        }
    }

    // Skill / position cursor navigation (when not holding ZR gauge)
    if (!zr_held) {
        if (!ui.is_position_swap && !ui.is_skill_following && (in.buttons_down & Btn::Y) != 0u) {
            cancel_pending_click(out);
            (void)cycle_skill_slot(ui, out);
        }

        if (std::hypot(in.stick_lx, in.stick_ly) > kStickDeadzone) {
            cancel_pending_click(out);
        }
        (void)update_stick_pointer(dt_sec, in, 1.0f, out);

        float dx = 0.0f, dy = 0.0f;
        if ((in.buttons_down & Btn::Left) != 0u) dx = -1.0f;
        else if ((in.buttons_down & Btn::Right) != 0u) dx = 1.0f;
        if ((in.buttons_down & Btn::Up) != 0u) dy = -1.0f;
        else if ((in.buttons_down & Btn::Down) != 0u) dy = 1.0f;
        if (dx != 0.0f || dy != 0.0f) {
            cancel_pending_click(out);
            (void)snap_dpad_to_target(dx, dy, ui, out);
        }

        if ((in.buttons_down & Btn::A) != 0u) {
            if (pending_click_.active) {
                // Ignore duplicate A presses while an in-flight couple synthetic click is settling
                // so rapid A->A double-taps never double-click or leak into Sw[78].
            } else if (pending_snap_hover_.active) {
                pending_snap_hover_.click_after_arrive = true;
            } else if (snapped_target_id_ != 0 || pointer_visible_) {
                sync_and_click_focused(ui, 0, out);
            } else if (!ui.is_position_swap && !ui.is_skill_following) {
                if (const mv::MvInteractiveTarget* couple = find_active_couple_target(ui)) {
                    // 1-press A directly targets the active H-scene couple at its verified opaque
                    // hit point with kTouchHoverSynthFrames settle so CE0010 finishes and CE0163
                    // enters Sw[78] reliably in one press!
                    snapped_target_id_ = couple->id;
                    ptr_x_ = couple->hit_x();
                    ptr_y_ = couple->hit_y();
                    pointer_visible_ = false;
                    mode_ = InputFocusMode::GamepadNav;
                    start_synthetic_click(couple->hit_x(), couple->hit_y(),
                                          kTouchHoverSynthFrames, 0, true,
                                          ui.is_hover_event_running, out, true);
                } else if (!ui.targets.empty()) {
                    const auto& t = ui.targets.front();
                    const bool skip_neutral =
                        (t.id <= -100 && (ui.is_picture_input_disabled || ui.is_position_swap));
                    begin_snap_hover(t.id, t.hit_x(), t.hit_y(), false, out, skip_neutral);
                } else {
                    emit_or_defer_pcc_click(ptr_x_, ptr_y_, 0, ui.is_hover_event_running, out);
                }
            } else if (!ui.targets.empty()) {
                const auto& t = ui.targets.front();
                const bool skip_neutral =
                    (t.id <= -100 && (ui.is_picture_input_disabled || ui.is_position_swap));
                begin_snap_hover(t.id, t.hit_x(), t.hit_y(), false, out, skip_neutral);
            } else {
                emit_or_defer_pcc_click(ptr_x_, ptr_y_, 0, ui.is_hover_event_running, out);
            }
        }
    }
}

void SwitchInputFusion::update_diary(float dt_sec, const mv::MvUiInputState& ui,
                                     const platform::InputFrame& in,
                                     std::vector<mv::MvInputEvent>& out) {
    // Map004 / Map146 Diary (Scene_Map + PictureCallCommon):
    //   L -> click Pic #14 (prev page), R -> click Pic #15 (next page),
    //   Y -> click Pic #17 (secret notebook toggle, when present), B -> Right-Click (CE0330 redraw),
    //   Left stick -> fallback pointer, D-pad -> snap #5..#8/#14/#15/#17 + A click.
    auto fire_diary_shortcut = [&](int pic_id, float fallback_x, float fallback_y) {
        float tx = fallback_x, ty = fallback_y;
        if (!find_target_center(ui, pic_id, tx, ty)) return;
        snapped_target_id_ = 0;
        pointer_visible_ = false;
        pending_snap_hover_ = PendingSnapHover{};
        ptr_x_ = tx;
        ptr_y_ = ty;
        mode_ = InputFocusMode::GamepadNav;
        if (pending_click_.active &&
            std::hypot(pending_click_.x - tx, pending_click_.y - ty) <= 2.0f) {
            return;
        }
        if (has_sent_onscreen_mouse_ &&
            std::hypot(last_sent_mouse_x_ - tx, last_sent_mouse_y_ - ty) <= 2.0f) {
            emit_or_defer_pcc_click(tx, ty, 0, ui.is_hover_event_running, out);
        } else {
            start_synthetic_click(tx, ty, kTouchHoverSynthFrames, 0, true,
                                  ui.is_hover_event_running, out, true);
        }
    };

    if ((in.buttons_down & Btn::L) != 0u) {
        fire_diary_shortcut(14, 140.0f, 200.0f);
        return;
    }
    if ((in.buttons_down & Btn::R) != 0u) {
        fire_diary_shortcut(15, 610.0f, 200.0f);
        return;
    }
    if ((in.buttons_down & Btn::Y) != 0u) {
        fire_diary_shortcut(17, 670.0f, 30.0f);
        return;
    }
    if ((in.buttons_down & Btn::B) != 0u) {
        cancel_pending_click(out);
        emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out);
        return;
    }

    if (std::hypot(in.stick_lx, in.stick_ly) > kStickDeadzone) {
        cancel_pending_click(out);
    }
    (void)update_stick_pointer(dt_sec, in, 1.0f, out);

    float dx = 0.0f, dy = 0.0f;
    if ((in.buttons_down & Btn::Left) != 0u) dx = -1.0f;
    else if ((in.buttons_down & Btn::Right) != 0u) dx = 1.0f;
    if ((in.buttons_down & Btn::Up) != 0u) dy = -1.0f;
    else if ((in.buttons_down & Btn::Down) != 0u) dy = 1.0f;
    if (dx != 0.0f || dy != 0.0f) {
        cancel_pending_click(out);
        (void)snap_dpad_to_target(dx, dy, ui, out);
    }
    if ((in.buttons_down & Btn::A) != 0u) {
        if (pending_snap_hover_.active) {
            pending_snap_hover_.click_after_arrive = true;
        } else if (snapped_target_id_ != 0 || pointer_visible_) {
            sync_and_click_focused(ui, 0, out);
        } else {
            // Skip diary entry animation (EV05 TouchInput.isTriggered)
            emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 0, out);
        }
    }
}

void SwitchInputFusion::update(float dt_sec, const platform::InputFrame& in,
                               const InputFusionContext& ctx,
                               std::vector<mv::MvInputEvent>& out_events) {
    out_events.clear();
    if (!(dt_sec > 0.0f)) dt_sec = 1.0f / 60.0f;

    // Complete any 1-frame-held virtual key pulse (Key 84 tasukete / Key 13 NormalHub A)
    // after MV Input.update() observed KeyDown for a full tick on the previous frame.
    release_pending_key(out_events);

    mv::MvUiInputState fallback_ui{};
    const mv::MvUiInputState& ui = ctx.ui_state ? *ctx.ui_state : fallback_ui;
    const bool is_map = ctx.ui_state ? ui.is_map_scene : ctx.is_map_scene;
    const bool is_menu = ctx.ui_state ? ui.is_choice_or_menu : ctx.is_choice_or_menu;
    const bool is_msg = ctx.ui_state
                            ? (ui.is_message_busy || ui.has_blocking_message_window)
                            : ctx.is_message_busy;
    const bool is_closing = ctx.ui_state && ui.has_closing_modal_window;
    const bool is_fading = ctx.ui_state && ui.is_screen_fading;
    const bool is_scene_changing = ctx.ui_state && ui.is_scene_changing;
    const mv::MvGameplayMode gmode = ui.gameplay_mode;
    const bool is_placement = ui.is_position_swap || ui.is_call_heroine_placement;

    // Classify current input domain.
    // Note: on Scene_Map, `is_screen_fading` also reflects blackout `$gameScreen._brightness < 245`
    // (used for 800+ blackout narration/choice cutscenes), so Scene_Map `ModalOrMenu`/`Dialogue`
    // take precedence over `is_fading`, whereas `is_scene_changing` (`SceneManager._nextScene != null`)
    // and non-Map `_fadeDuration > 0` always enter `FadeOrLoading` first!
    InputDomain cur_domain = InputDomain::MapGameplay;
    if (is_scene_changing || (!is_map && is_fading)) {
        cur_domain = InputDomain::FadeOrLoading;
    } else if (!is_map || is_menu || is_closing) {
        cur_domain = InputDomain::ModalOrMenu;
    } else if (is_msg) {
        cur_domain = InputDomain::Dialogue;
    } else if (is_fading) {
        cur_domain = InputDomain::FadeOrLoading;
    }

    // Release any button that has been let go, clear menu stick lock once recentered,
    // and immediately allow a brand-new intentional touch press.
    suppressed_buttons_ &= in.buttons_held;
    if (std::fabs(in.stick_lx) <= kMenuStickDeadzone &&
        std::fabs(in.stick_ly) <= kMenuStickDeadzone) {
        menu_stick_suppressed_ = false;
    }
    if (in.touch_just_pressed) {
        touch_suppressed_until_release_ = false;
    }

    // Unified domain / mode / map / placement boundary detection (evaluated BEFORE mutating last_*).
    const InputDomain prev_domain = last_domain_;
    const bool domain_changed = (prev_domain != InputDomain::Unset && cur_domain != prev_domain);
    const bool mode_changed =
        (prev_domain != InputDomain::Unset && gmode != last_gameplay_mode_);
    const bool map_changed = (last_map_id_ >= 0 && ui.map_id != last_map_id_);
    const bool placement_changed =
        (prev_domain != InputDomain::Unset && is_placement != prev_placement_mode_);
    const bool crossed_boundary = domain_changed || mode_changed || map_changed ||
                                  placement_changed || suppress_carried_on_next_update_;
    suppress_carried_on_next_update_ = false;
    const bool returned_from_modal =
        (prev_domain == InputDomain::ModalOrMenu || prev_domain == InputDomain::Dialogue) &&
        cur_domain == InputDomain::MapGameplay;

    // Safety clears for multi-beat cutscene skip (`dialogue_skip_active_`).
    if (cur_domain == InputDomain::ModalOrMenu || ui.is_choice_queued || !ui.is_event_running ||
        gmode != mv::MvGameplayMode::NormalHub ||
        ((in.buttons_held & (Btn::Y | Btn::ZR)) == 0u)) {
        if (ui.is_choice_queued && ((in.buttons_held & (Btn::Y | Btn::ZR)) != 0u)) {
            suppressed_buttons_ |= (in.buttons_held & (Btn::Y | Btn::ZR));
        }
        dialogue_skip_active_ = false;
    }

    if (crossed_boundary) {
        // Suppress ONLY buttons carried from prior frames (fresh `buttons_down` remain responsive).
        std::uint64_t carried_held = in.buttons_held & ~in.buttons_down;
        if (cur_domain == InputDomain::Dialogue && dialogue_skip_active_ && ui.is_event_running &&
            ui.has_active_dialogue_session && !ui.is_choice_queued) {
            // Preserve intentional continuous Y/ZR skip across multi-beat cutscene gaps.
            carried_held &= ~(Btn::Y | Btn::ZR);
            suppressed_buttons_ &= ~(Btn::Y | Btn::ZR);
        }
        suppressed_buttons_ |= carried_held;

        if (cur_domain == InputDomain::ModalOrMenu &&
            (std::fabs(in.stick_lx) > kMenuStickDeadzone ||
             std::fabs(in.stick_ly) > kMenuStickDeadzone)) {
            menu_stick_suppressed_ = true;
        }
        if (!in.touch_just_pressed &&
            (in.touch_down || in.touch_just_released || in.touch_tapped)) {
            touch_suppressed_until_release_ = true;
        }
    }

    // Build masked input frame `eff` for all domain & per-mode handlers (raw `in` is kept
    // ONLY for the 30-frame `tasukete` safety chord below).
    platform::InputFrame eff = in;
    eff.buttons_down = in.buttons_down & ~suppressed_buttons_;
    eff.buttons_held = in.buttons_held & ~suppressed_buttons_;
    if (touch_suppressed_until_release_) {
        eff.touch_down = false;
        eff.touch_just_pressed = false;
        eff.touch_just_released = false;
        eff.touch_tapped = false;
        if (!in.touch_down) {
            touch_suppressed_until_release_ = false;
        }
    }

    // 0. Mode / Map / Room transition cleanup (never carry stale held buttons or stale focus across transitions)
    if (ui.map_id != last_map_id_ || gmode != last_gameplay_mode_ ||
        ui.hub_location_id != last_hub_loc_) {
        if (gmode != last_gameplay_mode_ || map_changed) {
            clear_gauge_assist(out_events);
            cancel_pending_click(out_events);
            release_all_held_mouse(out_events);
            release_all_held_keys(out_events);
            pending_snap_hover_ = PendingSnapHover{};
            panel_idx_ = 0;
            panel_hover_settle_frames_ = 0;
        }
        if (ui.map_id != last_map_id_ || ui.hub_location_id != last_hub_loc_) {
            snapped_target_id_ = 0;
            pending_snap_hover_ = PendingSnapHover{};
            position_swap_touch_preview_ = false;
            prev_skill_following_ = false;
            prev_placement_mode_ = false;
            need_placement_auto_snap_ = false;
        }
        last_map_id_ = ui.map_id;
        last_gameplay_mode_ = gmode;
        last_hub_loc_ = ui.hub_location_id;
    }

    // 1. A3 LOCKED `tasukete` safety chord: L + R + Minus held >= 30 frames (0.5s) -> Key 84 ('T')
    constexpr std::uint64_t kTasuketeMask = Btn::L | Btn::R | Btn::Minus;
    if (ui.can_tasukete && ((in.buttons_held & kTasuketeMask) == kTasuketeMask)) {
        if (!tasukete_fired_) {
            ++tasukete_hold_frames_;
            if (tasukete_hold_frames_ >= kTasuketeHoldFrames) {
                tasukete_fired_ = true;
                pulse_key_1f(84, out_events);
                last_domain_ = cur_domain;
                return;
            }
        }
    } else {
        tasukete_hold_frames_ = 0;
        tasukete_fired_ = false;
    }

    // 2. Scene transition / Screen fade (`FadeOrLoading`): cleanly drop all transient holds!
    if (cur_domain == InputDomain::FadeOrLoading) {
        clear_gauge_assist(out_events);
        cancel_pending_click(out_events);
        release_all_held_mouse(out_events);
        release_all_held_keys(out_events);
        if (menu_touch_active_) {
            out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::TouchEnd, 0, 0,
                                                  0.0f, 0.0f, 0.0f, 0.0f});
            menu_touch_active_ = false;
        }
        pointer_visible_ = false;
        snapped_target_id_ = 0;
        pending_snap_hover_ = PendingSnapHover{};
        position_swap_touch_preview_ = false;
        menu_stick_dir_ = 0;
        menu_stick_accum_sec_ = 0.0f;
        prev_skill_following_ = ui.is_skill_following;
        need_placement_auto_snap_ = is_placement;
        prev_placement_mode_ = is_placement;
        last_domain_ = cur_domain;
        return;
    }

    // 3. Active modal menu / choice list / non-Map scene (sai_Scenefile, SkillTree, Glossary, Gallery, Shop, Options)
    if (cur_domain == InputDomain::ModalOrMenu) {
        clear_gauge_assist(out_events);
        cancel_pending_click(out_events);
        release_all_held_mouse(out_events);
        park_cursor_if_needed(out_events);
        position_swap_touch_preview_ = false;
        prev_skill_following_ = ui.is_skill_following;
        prev_placement_mode_ = is_placement;
        need_placement_auto_snap_ = false;
        mode_ = InputFocusMode::GamepadNav;

        // Touch in menus (e.g. tapping one of the 16 save slots in sai_Scenefile),
        // including single-frame fast capacitive taps (`touch_tapped`).
        // Gate TouchMove and TouchEnd strictly on `menu_touch_active_` so cross-domain
        // finger drags/releases never synthesize bogus menu touches!
        if (eff.touch_just_pressed) {
            float tx = 0.0f, ty = 0.0f;
            if (rhi::map_screen_to_canvas(ctx.canvas_vp_logical,
                                          static_cast<float>(mv::kMvLogicalW),
                                          static_cast<float>(mv::kMvLogicalH),
                                          eff.touch_x, eff.touch_y, tx, ty)) {
                out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::TouchStart, 0, 0,
                                                      tx, ty, 0.0f, 0.0f});
                menu_touch_active_ = true;
            }
        } else if (eff.touch_down && menu_touch_active_) {
            float tx = 0.0f, ty = 0.0f;
            if (rhi::map_screen_to_canvas(ctx.canvas_vp_logical,
                                          static_cast<float>(mv::kMvLogicalW),
                                          static_cast<float>(mv::kMvLogicalH),
                                          eff.touch_x, eff.touch_y, tx, ty)) {
                out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::TouchMove, 0, 0,
                                                      tx, ty, 0.0f, 0.0f});
            }
        } else if (eff.touch_just_released && menu_touch_active_) {
            out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::TouchEnd, 0, 0,
                                                  0.0f, 0.0f, 0.0f, 0.0f});
            menu_touch_active_ = false;
        } else if (eff.touch_tapped && !eff.touch_just_released) {
            float tx = 0.0f, ty = 0.0f;
            if (rhi::map_screen_to_canvas(ctx.canvas_vp_logical,
                                          static_cast<float>(mv::kMvLogicalW),
                                          static_cast<float>(mv::kMvLogicalH),
                                          eff.touch_x, eff.touch_y, tx, ty)) {
                out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::TouchStart, 0, 0,
                                                      tx, ty, 0.0f, 0.0f});
                out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::TouchEnd, 0, 0,
                                                      tx, ty, 0.0f, 0.0f});
                menu_touch_active_ = false;
            }
        }

        std::uint64_t want = 0u;
        if (((eff.buttons_held | eff.buttons_down) & Btn::Left) != 0u) want |= kKeyLeft;
        if (((eff.buttons_held | eff.buttons_down) & Btn::Up) != 0u) want |= kKeyUp;
        if (((eff.buttons_held | eff.buttons_down) & Btn::Right) != 0u) want |= kKeyRight;
        if (((eff.buttons_held | eff.buttons_down) & Btn::Down) != 0u) want |= kKeyDown;
        // One-shot A and B prevent both cross-domain confirm passthrough AND 24-frame nested
        // `Window_Selectable` `Input.isRepeated('ok')` cascades!
        if (((eff.buttons_held | eff.buttons_down) & Btn::A) != 0u) {
            want |= kKeyOk;
            suppressed_buttons_ |= Btn::A;
        }
        if (((eff.buttons_held | eff.buttons_down) & Btn::B) != 0u) {
            want |= kKeyEscape;
            suppressed_buttons_ |= Btn::B;
        }
        if (((eff.buttons_held | eff.buttons_down) & Btn::L) != 0u) want |= kKeyPageUp;
        if (((eff.buttons_held | eff.buttons_down) & Btn::R) != 0u) want |= kKeyPageDn;

        // Left stick directional repeat in menus (0.25 deadzone, 0.15s repeat),
        // suppressed until recentered if stick was already deflected before menu entry.
        int sdir = 0;
        if (!menu_stick_suppressed_ &&
            (std::fabs(eff.stick_lx) > kMenuStickDeadzone ||
             std::fabs(eff.stick_ly) > kMenuStickDeadzone)) {
            if (std::fabs(eff.stick_lx) >= std::fabs(eff.stick_ly)) {
                sdir = (eff.stick_lx < 0.0f) ? 1 : 3;
            } else {
                sdir = (eff.stick_ly < 0.0f) ? 2 : 4;
            }
        }
        if (sdir != 0) {
            bool pulse = false;
            if (sdir != menu_stick_dir_) {
                menu_stick_dir_ = sdir;
                menu_stick_accum_sec_ = 0.0f;
                pulse = true;
            } else {
                menu_stick_accum_sec_ += dt_sec;
                if (menu_stick_accum_sec_ >= kMenuStickRepeatSec) {
                    menu_stick_accum_sec_ -= kMenuStickRepeatSec;
                    pulse = true;
                }
            }
            if (pulse) {
                if (sdir == 1) want |= kKeyLeft;
                else if (sdir == 2) want |= kKeyUp;
                else if (sdir == 3) want |= kKeyRight;
                else if (sdir == 4) want |= kKeyDown;
            }
        } else {
            menu_stick_dir_ = 0;
            menu_stick_accum_sec_ = 0.0f;
        }

        emit_key_sync(want, out_events);
        last_domain_ = cur_domain;
        return;
    }

    // 4. Active Dialogue on Scene_Map (0-frame hide cursor; A=ok, B=cancel, X=hide, Y/ZR=skip)
    if (cur_domain == InputDomain::Dialogue) {
        clear_gauge_assist(out_events);
        cancel_pending_click(out_events);
        release_all_held_mouse(out_events);
        if (menu_touch_active_) {
            out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::TouchEnd, 0, 0,
                                                  0.0f, 0.0f, 0.0f, 0.0f});
            menu_touch_active_ = false;
        }
        pointer_visible_ = false;
        snapped_target_id_ = 0;
        pending_snap_hover_ = PendingSnapHover{};
        position_swap_touch_preview_ = false;
        menu_stick_dir_ = 0;
        menu_stick_accum_sec_ = 0.0f;
        prev_skill_following_ = ui.is_skill_following;
        prev_placement_mode_ = is_placement;
        need_placement_auto_snap_ = false;

        std::uint64_t want = 0u;
        // Intentional post-entry hold-A fast-forward stays supported (carried A from prior
        // domain was already masked out via `suppressed_buttons_`); touch avoids double-advance
        // on multi-frame taps where `touch_tapped && touch_just_released` are both true.
        if (((eff.buttons_held | eff.buttons_down) & Btn::A) != 0u ||
            eff.touch_just_pressed || (eff.touch_tapped && !eff.touch_just_released)) {
            want |= kKeyOk;
        }
        if (((eff.buttons_held | eff.buttons_down) & Btn::B) != 0u) {
            want |= kKeyEscape;
            suppressed_buttons_ |= Btn::B;
        }
        if (((eff.buttons_held | eff.buttons_down) & Btn::X) != 0u) {
            want |= kKeyShift;
        }
        // Emergency-stop skip (`Ctrl`) immediately if a choice is queued!
        if (!ui.is_choice_queued &&
            (((eff.buttons_held | eff.buttons_down) & (Btn::Y | Btn::ZR)) != 0u)) {
            want |= kKeyControl;
            dialogue_skip_active_ = true;
        }
        emit_key_sync(want, out_events);
        last_domain_ = cur_domain;
        return;
    }

    // 4b. MapGameplay domain entry cleanup
    if (menu_touch_active_) {
        out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::TouchEnd, 0, 0,
                                              0.0f, 0.0f, 0.0f, 0.0f});
        menu_touch_active_ = false;
    }
    if (domain_changed) {
        release_all_held_keys(out_events);
        menu_stick_dir_ = 0;
        menu_stick_accum_sec_ = 0.0f;
    }
    last_domain_ = cur_domain;

    const bool skill_follow_rising = (!prev_skill_following_ && ui.is_skill_following);
    prev_skill_following_ = ui.is_skill_following;

    // Handle placement entry/exit BEFORE advancing multi-frame synthetic click/hover pipelines
    // so an in-flight couple/button click can never fire a stray MouseDown across Sw[78]/Sw[1636]!
    if ((!prev_placement_mode_ && is_placement) || (returned_from_modal && is_placement)) {
        cancel_pending_click(out_events);
        release_all_held_mouse(out_events);
        pending_snap_hover_ = PendingSnapHover{};
        need_placement_auto_snap_ = true;
    } else if (prev_placement_mode_ && !is_placement) {
        cancel_pending_click(out_events);
        release_all_held_mouse(out_events);
        need_placement_auto_snap_ = false;
        snapped_target_id_ = 0;
        pending_snap_hover_ = PendingSnapHover{};
        position_swap_touch_preview_ = false;
    }
    prev_placement_mode_ = is_placement;
    if (!is_placement) {
        position_swap_touch_preview_ = false;
    }

    // 5. Advance multi-frame synthetic click & neutral hover-break pipelines
    //    (advance pending_click_ BEFORE pending_snap_hover_ so a newly deferred snap click
    //    does not double-step on the same frame).
    advance_pending_click(ui.is_hover_event_running, out_events);
    advance_pending_snap_hover(ui, out_events);

    // 6. Handheld 1:1 Capacitive Touch Input (always active on Scene_Map!)
    const bool any_touch =
        eff.touch_just_pressed || eff.touch_down || eff.touch_just_released || eff.touch_tapped;
    if (any_touch) {
        pointer_visible_ = false;
        snapped_target_id_ = 0;
        pending_snap_hover_ = PendingSnapHover{};
        need_placement_auto_snap_ = false;
        mode_ = InputFocusMode::TouchHoverClick;

        // Touch immediately yields closed-loop gauge assist on MathDrill/Dishwash
        // and interrupts any active gamepad PictureDrag session cleanly!
        if (gauge_assist_active_) {
            clear_gauge_assist(out_events);
        }
        if (gamepad_drag_active_) {
            release_all_held_mouse(out_events);
        }

        float cx = 0.0f, cy = 0.0f;
        const bool in_stage = rhi::map_screen_to_canvas(ctx.canvas_vp_logical,
                                                        static_cast<float>(mv::kMvLogicalW),
                                                        static_cast<float>(mv::kMvLogicalH),
                                                        eff.touch_x, eff.touch_y, cx, cy);

        // During Sw[78] position swap & Sw[1636] Call Heroine placement, touch-down/drag previews
        // MouseMove ONLY so native Pic #97 blue silhouette tracks the finger; release/tap confirms!
        if (is_placement) {
            cancel_pending_click(out_events);
            if (left_mouse_held_) {
                out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                                      left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
                left_mouse_held_ = false;
                touch_direct_active_ = false;
            }
            if ((eff.touch_just_pressed || eff.touch_down) && in_stage) {
                ptr_x_ = cx;
                ptr_y_ = cy;
                emit_mouse_move(cx, cy, out_events);
                position_swap_touch_preview_ = true;
            } else if (eff.touch_just_released && position_swap_touch_preview_) {
                const float rx = in_stage ? cx : ptr_x_;
                const float ry = in_stage ? cy : ptr_y_;
                ptr_x_ = rx;
                ptr_y_ = ry;
                emit_mouse_click_1f(rx, ry, 0, out_events);
                position_swap_touch_preview_ = false;
            } else if (eff.touch_tapped && !eff.touch_just_released && in_stage) {
                ptr_x_ = cx;
                ptr_y_ = cy;
                emit_mouse_click_1f(cx, cy, 0, out_events);
                position_swap_touch_preview_ = false;
            }
            if ((eff.buttons_down & Btn::B) != 0u) {
                position_swap_touch_preview_ = false;
                ptr_x_ = kNeutralRightClickX;
                ptr_y_ = kNeutralRightClickY;
                emit_mouse_click_1f(kNeutralRightClickX, kNeutralRightClickY, 2, out_events);
            }
            return;
        }

        bool hits_drag_target = false;
        if (in_stage && ui.is_picture_drag_active) {
            for (const auto& dt : ui.drag_targets) {
                if (cx >= dt.rect.x && cx <= dt.rect.x + dt.rect.w &&
                    cy >= dt.rect.y && cy <= dt.rect.y + dt.rect.h) {
                    hits_drag_target = true;
                    break;
                }
            }
        }
        const bool direct_drag = is_direct_touch_mode(gmode) || hits_drag_target;

        if (direct_drag) {
            if (eff.touch_just_pressed && in_stage) {
                if (left_mouse_held_) {
                    out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                                          left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
                    left_mouse_held_ = false;
                }
                ptr_x_ = cx;
                ptr_y_ = cy;
                emit_mouse_move(cx, cy, out_events);
                out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0, 0,
                                                      cx, cy, 0.0f, 0.0f});
                left_mouse_held_ = true;
                left_mouse_x_ = cx;
                left_mouse_y_ = cy;
                touch_direct_active_ = true;
            } else if (eff.touch_down && touch_direct_active_ && in_stage) {
                ptr_x_ = cx;
                ptr_y_ = cy;
                left_mouse_x_ = cx;
                left_mouse_y_ = cy;
                emit_mouse_move(cx, cy, out_events);
            } else if (eff.touch_just_released && touch_direct_active_) {
                const float ux = in_stage ? cx : left_mouse_x_;
                const float uy = in_stage ? cy : left_mouse_y_;
                out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                                      ux, uy, 0.0f, 0.0f});
                left_mouse_held_ = false;
                touch_direct_active_ = false;
            } else if (eff.touch_tapped && !eff.touch_just_released && in_stage) {
                if (left_mouse_held_) {
                    out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                                          left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
                    left_mouse_held_ = false;
                }
                ptr_x_ = cx;
                ptr_y_ = cy;
                if ((gmode == mv::MvGameplayMode::SleepDrag ||
                     gmode == mv::MvGameplayMode::HSceneGauge) &&
                    !hits_drag_target) {
                    start_synthetic_click(cx, cy, kTouchHoverSynthFrames, 0, true,
                                          ui.is_hover_event_running, out_events, true);
                } else {
                    emit_mouse_click_1f(cx, cy, 0, out_events);
                }
            }

            // Allow non-conflicting Joy-Con buttons (A/X/ZL/L/R/B) while touching in
            // gauge/minigame/H-scene/SleepDrag modes.
            const float rc_x = touch_direct_active_ ? left_mouse_x_ : kNeutralStageX;
            const float rc_y = touch_direct_active_ ? left_mouse_y_ : kNeutralStageY;
            switch (gmode) {
            case mv::MvGameplayMode::MathDrill:
                if ((eff.buttons_down & (Btn::A | Btn::B | Btn::ZL | Btn::X)) != 0u) {
                    emit_mouse_click_1f(rc_x, rc_y, 2, out_events);
                }
                break;
            case mv::MvGameplayMode::Dishwash:
            case mv::MvGameplayMode::FishingHit:
                if ((eff.buttons_down & (Btn::ZL | Btn::B)) != 0u) {
                    emit_mouse_click_1f(rc_x, rc_y, 2, out_events);
                }
                break;
            case mv::MvGameplayMode::PullUp:
                if ((eff.buttons_down & Btn::B) != 0u) {
                    emit_mouse_click_1f(rc_x, rc_y, 2, out_events);
                }
                break;
            case mv::MvGameplayMode::WaiterServe:
                if ((eff.buttons_down & (Btn::B | Btn::ZL | Btn::X)) != 0u) {
                    emit_mouse_click_1f(rc_x, rc_y, 2, out_events);
                }
                break;
            case mv::MvGameplayMode::HSceneGauge: {
                std::uint64_t want_keys = 0u;
                if ((eff.buttons_held & Btn::X) != 0u || (eff.buttons_down & Btn::X) != 0u) {
                    want_keys |= kKeyOk;
                }
                emit_key_sync(want_keys, out_events);
                if (ui.can_switch_skill_tab) {
                    if ((eff.buttons_down & Btn::L) != 0u) {
                        out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0,
                                                              ptr_x_, ptr_y_, 0.0f, -120.0f});
                    } else if ((eff.buttons_down & Btn::R) != 0u) {
                        out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0,
                                                              ptr_x_, ptr_y_, 0.0f, 120.0f});
                    }
                }
                if ((eff.buttons_down & (Btn::ZL | Btn::B)) != 0u) {
                    emit_mouse_click_1f(rc_x, rc_y, 2, out_events);
                }
                break;
            }
            case mv::MvGameplayMode::SleepDrag:
                if ((eff.buttons_down & Btn::L) != 0u) {
                    out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0,
                                                          ptr_x_, ptr_y_, 0.0f, -120.0f});
                } else if ((eff.buttons_down & Btn::R) != 0u) {
                    out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0,
                                                          ptr_x_, ptr_y_, 0.0f, 120.0f});
                }
                if ((eff.buttons_down & Btn::B) != 0u) {
                    release_all_held_mouse(out_events);
                    emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out_events);
                }
                break;
            default:
                break;
            }
            return;
        }

        // Standard hub/UI tap: 2-frame hover-then-click with 1-frame neutral break for PictureCallCommon!
        if (in_stage && (eff.touch_just_pressed || (eff.touch_tapped && !eff.touch_just_released))) {
            ptr_x_ = cx;
            ptr_y_ = cy;
            start_synthetic_click(cx, cy, kTouchHoverSynthFrames, 0, true,
                                  ui.is_hover_event_running, out_events, true);
        }
        return;
    }

    // Auto-snap on placement entry (Sw[78] / Sw[1636]) or modal-cancel return so native Pic #97
    // blue silhouette + warm-gold focus frame light up immediately with 0 MouseMove(0,0) flicker.
    if (need_placement_auto_snap_ && is_placement &&
        !(gmode == mv::MvGameplayMode::NormalHub && ui.is_event_running)) {
        if (std::hypot(eff.stick_lx, eff.stick_ly) > kStickDeadzone) {
            need_placement_auto_snap_ = false;
        } else {
            const mv::MvInteractiveTarget* best = nullptr;
            float best_dist = std::numeric_limits<float>::max();
            for (const auto& t : ui.targets) {
                if (t.id > -100 || (!t.has_click && !t.has_hover)) continue;
                const float d = std::hypot(t.hit_x() - ptr_x_, t.hit_y() - ptr_y_);
                if (!best || d < best_dist) {
                    best_dist = d;
                    best = &t;
                }
            }
            if (best) {
                begin_snap_hover(best->id, best->hit_x(), best->hit_y(), false, out_events,
                                 /*skip_neutral_break=*/true);
                need_placement_auto_snap_ = false;
            }
        }
    }

    // Bug 3 ergonomic flow: on Sw[25] (`is_skill_following`) rising edge (false -> true),
    // auto-snap focus straight onto a heroine target (#20..25 / #31..34) so player can cast with A!
    if (skill_follow_rising && !is_placement &&
        (gmode == mv::MvGameplayMode::NormalHub || gmode == mv::MvGameplayMode::HSceneGauge) &&
        !(gmode == mv::MvGameplayMode::NormalHub && ui.is_event_running)) {
        (void)snap_to_heroine_target(ui, gmode == mv::MvGameplayMode::HSceneGauge, out_events);
    }

    // 7. Dispatch per-mode Gamepad State Machine (all 23 MvGameplayMode states)
    if (is_discrete_no_cursor_mode(gmode)) {
        pointer_visible_ = false;
    }

    switch (gmode) {
    case mv::MvGameplayMode::MathDrill:
        release_all_held_keys(out_events);
        update_gauge_assist(ui, eff, true, out_events);
        return;

    case mv::MvGameplayMode::Dishwash:
        release_all_held_keys(out_events);
        update_gauge_assist(ui, eff, false, out_events);
        return;

    case mv::MvGameplayMode::RightPanelPage1:
        release_all_held_keys(out_events);
        update_right_panel_grid(false, eff, out_events);
        return;

    case mv::MvGameplayMode::RightPanelPage2:
        release_all_held_keys(out_events);
        update_right_panel_grid(true, eff, out_events);
        return;

    case mv::MvGameplayMode::WaiterServe:
        release_all_held_keys(out_events);
        update_waiter_serve(eff, out_events);
        return;

    case mv::MvGameplayMode::RingToss:
        release_all_held_keys(out_events);
        update_ring_toss(eff, out_events);
        return;

    case mv::MvGameplayMode::ShootingGallery:
        release_all_held_keys(out_events);
        update_shooting_gallery(dt_sec, eff, out_events);
        return;

    case mv::MvGameplayMode::SleepDrag:
        release_all_held_keys(out_events);
        update_sleep_drag(dt_sec, ui, eff, out_events);
        return;

    case mv::MvGameplayMode::HSceneGauge:
        update_hscene(dt_sec, ui, eff, out_events);
        return;

    case mv::MvGameplayMode::DiaryScreen:
        release_all_held_keys(out_events);
        update_diary(dt_sec, ui, eff, out_events);
        return;

    case mv::MvGameplayMode::Calligraphy:
    case mv::MvGameplayMode::PullUp:
    case mv::MvGameplayMode::FishingHit: {
        release_all_held_keys(out_events);
        const bool hold = ((eff.buttons_held & (Btn::A | Btn::ZR)) != 0u) ||
                          ((eff.buttons_down & (Btn::A | Btn::ZR)) != 0u);
        if (hold && !left_mouse_held_) {
            left_mouse_held_ = true;
            left_mouse_x_ = kNeutralStageX;
            left_mouse_y_ = kNeutralStageY;
            emit_mouse_move(left_mouse_x_, left_mouse_y_, out_events);
            out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseDown, 0, 0,
                                                  left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
        } else if (!hold && left_mouse_held_) {
            out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::MouseUp, 0, 0,
                                                  left_mouse_x_, left_mouse_y_, 0.0f, 0.0f});
            left_mouse_held_ = false;
        }
        if (gmode == mv::MvGameplayMode::PullUp && ((eff.buttons_down & Btn::B) != 0u)) {
            emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out_events);
        } else if (gmode == mv::MvGameplayMode::FishingHit &&
                   ((eff.buttons_down & (Btn::ZL | Btn::B)) != 0u)) {
            emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out_events);
        }
        return;
    }

    case mv::MvGameplayMode::FishingWait:
        release_all_held_keys(out_events);
        if ((eff.buttons_down & Btn::B) != 0u) {
            emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out_events);
        }
        return;

    case mv::MvGameplayMode::CampfireSelect:
        release_all_held_keys(out_events);
        if ((eff.buttons_down & (Btn::Left | Btn::L)) != 0u) {
            // Defeat Map114 Var[39]/Var[40] event-order race (EV06 writer > EV03 reader).
            start_synthetic_click(161.0f, 240.0f, 1, 0, false, false, out_events, false); // Map114 EV03 ◁
        } else if ((eff.buttons_down & (Btn::Right | Btn::R)) != 0u) {
            start_synthetic_click(360.0f, 240.0f, 1, 0, false, false, out_events, false); // Map114 EV01 ▷
        } else if ((eff.buttons_down & Btn::A) != 0u) {
            const float sx = (ui.campfire_start_rect.w > 4.0f)
                                 ? (ui.campfire_start_rect.x + ui.campfire_start_rect.w * 0.5f)
                                 : 260.0f;
            const float sy = (ui.campfire_start_rect.h > 4.0f)
                                 ? (ui.campfire_start_rect.y + ui.campfire_start_rect.h * 0.5f)
                                 : 200.0f;
            start_synthetic_click(sx, sy, 1, 0, false, false, out_events, false); // Map114 EV11 start bubble
        } else if ((eff.buttons_down & Btn::B) != 0u) {
            emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out_events);
        }
        return;

    case mv::MvGameplayMode::CampfireCook:
    case mv::MvGameplayMode::MenkoBattle: {
        // Zero-latency direct 'ok' key for fast -4/-5 px/f gauge sweeps (EV14 / Map010 EV102)
        std::uint64_t want = 0u;
        if ((eff.buttons_held & (Btn::A | Btn::ZR)) != 0u ||
            (eff.buttons_down & (Btn::A | Btn::ZR)) != 0u) {
            want |= kKeyOk;
        }
        emit_key_sync(want, out_events);
        return;
    }

    case mv::MvGameplayMode::MenkoMaint:
        release_all_held_keys(out_events);
        if ((eff.buttons_down & (Btn::Left | Btn::L)) != 0u) {
            snapped_target_id_ = 0;
            pointer_visible_ = false;
            pending_snap_hover_ = PendingSnapHover{};
            ptr_x_ = 285.0f;
            ptr_y_ = 127.0f;
            mode_ = InputFocusMode::GamepadNav;
            cancel_pending_click(out_events);
            emit_mouse_click_1f(285.0f, 127.0f, 0, out_events); // Map150 EV04 left card
        } else if ((eff.buttons_down & (Btn::Right | Btn::R)) != 0u) {
            snapped_target_id_ = 0;
            pointer_visible_ = false;
            pending_snap_hover_ = PendingSnapHover{};
            ptr_x_ = 507.0f;
            ptr_y_ = 127.0f;
            mode_ = InputFocusMode::GamepadNav;
            cancel_pending_click(out_events);
            emit_mouse_click_1f(507.0f, 127.0f, 0, out_events); // Map150 EV05 right card
        } else if ((eff.buttons_down & Btn::B) != 0u) {
            float ex = 55.0f, ey = 290.0f;
            (void)find_target_center(ui, 5, ex, ey);
            snapped_target_id_ = 0;
            pointer_visible_ = false;
            pending_snap_hover_ = PendingSnapHover{};
            ptr_x_ = ex;
            ptr_y_ = ey;
            mode_ = InputFocusMode::GamepadNav;
            start_synthetic_click(ex, ey, kTouchHoverSynthFrames, 0, true,
                                  ui.is_hover_event_running, out_events, true); // Pic #5 END
        } else {
            (void)update_stick_pointer(dt_sec, eff, 1.0f, out_events);
            float dy = 0.0f;
            if ((eff.buttons_down & Btn::Up) != 0u) dy = -1.0f;
            else if ((eff.buttons_down & Btn::Down) != 0u) dy = 1.0f;
            if (dy != 0.0f) (void)snap_dpad_to_target(0.0f, dy, ui, out_events);
            if ((eff.buttons_down & Btn::A) != 0u) {
                if (pending_snap_hover_.active) {
                    pending_snap_hover_.click_after_arrive = true;
                } else if (snapped_target_id_ != 0 || pointer_visible_) {
                    sync_and_click_focused(ui, 0, out_events);
                } else if (!ui.targets.empty()) {
                    const auto& t = ui.targets.front();
                    begin_snap_hover(t.id, t.hit_x(), t.hit_y(), false, out_events);
                } else {
                    emit_or_defer_pcc_click(ptr_x_, ptr_y_, 0, ui.is_hover_event_running, out_events);
                }
            }
        }
        return;

    case mv::MvGameplayMode::CharacterSelect:
        release_all_held_keys(out_events);
        if ((eff.buttons_down & (Btn::Left | Btn::L)) != 0u) {
            // Defeat Map009/053 Var[39]/Var[40] event-order race (writer EV07/EV10 > readers).
            start_synthetic_click(337.0f, 212.0f, 1, 0, false, false, out_events, false); // Map009/053 ←
        } else if ((eff.buttons_down & (Btn::Right | Btn::R)) != 0u) {
            start_synthetic_click(622.0f, 212.0f, 1, 0, false, false, out_events, false); // Map009/053 →
        } else if ((eff.buttons_down & Btn::A) != 0u) {
            start_synthetic_click(490.0f, 170.0f, 1, 0, false, false, out_events, false); // Map009/053 center confirm
        }
        return;

    case mv::MvGameplayMode::RightClickAdvance:
        release_all_held_keys(out_events);
        if ((eff.buttons_down & (Btn::B | Btn::ZL)) != 0u) {
            emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out_events);
        }
        return;

    case mv::MvGameplayMode::CameraAim: {
        release_all_held_keys(out_events);
        const float slow = ((eff.buttons_held & Btn::ZL) != 0u) ? kCameraSlowScale : 1.0f;
        (void)update_stick_pointer(dt_sec, eff, slow, out_events);
        float dx = 0.0f, dy = 0.0f;
        if ((eff.buttons_down & Btn::Left) != 0u) dx = -1.0f;
        else if ((eff.buttons_down & Btn::Right) != 0u) dx = 1.0f;
        if ((eff.buttons_down & Btn::Up) != 0u) dy = -1.0f;
        else if ((eff.buttons_down & Btn::Down) != 0u) dy = 1.0f;
        if (dx != 0.0f || dy != 0.0f) {
            (void)snap_dpad_to_target(dx, dy, ui, out_events);
        }
        if ((eff.buttons_down & (Btn::A | Btn::ZR)) != 0u) {
            if (pending_snap_hover_.active) {
                pending_snap_hover_.click_after_arrive = true;
            } else {
                sync_and_click_focused(ui, 0, out_events);
            }
        } else if ((eff.buttons_down & Btn::B) != 0u) {
            cancel_pending_click(out_events);
            snapped_target_id_ = 0;
            pointer_visible_ = false;
            pending_snap_hover_ = PendingSnapHover{};
            ptr_x_ = kNeutralRightClickX;
            ptr_y_ = kNeutralRightClickY;
            emit_mouse_click_1f(kNeutralRightClickX, kNeutralRightClickY, 2, out_events);
        }
        return;
    }

    case mv::MvGameplayMode::LaptopApp: {
        release_all_held_keys(out_events);
        (void)update_stick_pointer(dt_sec, eff, 1.0f, out_events);
        float dx = 0.0f, dy = 0.0f;
        if ((eff.buttons_down & Btn::Left) != 0u) dx = -1.0f;
        else if ((eff.buttons_down & Btn::Right) != 0u) dx = 1.0f;
        if ((eff.buttons_down & Btn::Up) != 0u) dy = -1.0f;
        else if ((eff.buttons_down & Btn::Down) != 0u) dy = 1.0f;
        if (dx != 0.0f || dy != 0.0f) (void)snap_dpad_to_target(dx, dy, ui, out_events);
        if ((eff.buttons_down & Btn::A) != 0u) {
            if (pending_snap_hover_.active) {
                pending_snap_hover_.click_after_arrive = true;
            } else if (snapped_target_id_ != 0 || pointer_visible_) {
                sync_and_click_focused(ui, 0, out_events);
            } else if (!ui.targets.empty()) {
                const auto& t = ui.targets.front();
                begin_snap_hover(t.id, t.hit_x(), t.hit_y(), false, out_events);
            } else {
                emit_or_defer_pcc_click(ptr_x_, ptr_y_, 0, ui.is_hover_event_running, out_events);
            }
        } else if ((eff.buttons_down & Btn::B) != 0u) {
            emit_mouse_click_1f(kNeutralStageX, kNeutralStageY, 2, out_events); // EV134/EV136 power off
        }
        return;
    }

    case mv::MvGameplayMode::NormalHub:
    default:
        break;
    }

    // 8. NormalHub (Map010 free exploration, Map017 Title, Cutscene/Event advance, Map010 selectors)
    release_all_held_keys(out_events);

    // If an event is running, or PictureCallCommon is disabled with NO active parallel selector
    // and NO exported targets (e.g. Map022 opening splash / Map007 pre-start / Map158 sunrise),
    // keep cursor hidden and hold Enter(13) for 1 full MV tick on A.
    if (ui.is_event_running ||
        (ui.is_picture_input_disabled && !ui.is_parallel_selector_active &&
         !ui.is_call_heroine_placement && ui.targets.empty())) {
        pointer_visible_ = false;
        snapped_target_id_ = 0;
        if ((eff.buttons_down & Btn::A) != 0u) {
            pulse_key_1f(13, out_events);
        }
        return;
    }

    // Left stick activates on-demand virtual pointer
    (void)update_stick_pointer(dt_sec, eff, 1.0f, out_events);

    // D-pad spatial snap across all interactive targets (Pic #1..100 + floating arrows -64..-67
    // + parallel room/selector hotspots) with 1-frame neutral hover-break!
    float dx = 0.0f, dy = 0.0f;
    if ((eff.buttons_down & Btn::Left) != 0u) dx = -1.0f;
    else if ((eff.buttons_down & Btn::Right) != 0u) dx = 1.0f;
    if ((eff.buttons_down & Btn::Up) != 0u) dy = -1.0f;
    else if ((eff.buttons_down & Btn::Down) != 0u) dy = 1.0f;
    if (dx != 0.0f || dy != 0.0f) {
        (void)snap_dpad_to_target(dx, dy, ui, out_events);
    }

    // Sw[1636] Call Heroine placement isolation (parity with Sw[78]):
    // skip L/R skill wheel, Y skill cycle/right-click, and Plus menu shortcut;
    // allow D-pad snap, Left Stick aiming, A confirm click, and B right-click cancel.
    if (ui.is_call_heroine_placement) {
        if ((eff.buttons_down & Btn::B) != 0u) {
            cancel_pending_click(out_events);
            snapped_target_id_ = 0;
            pointer_visible_ = false;
            pending_snap_hover_ = PendingSnapHover{};
            ptr_x_ = kNeutralRightClickX;
            ptr_y_ = kNeutralRightClickY;
            emit_mouse_click_1f(kNeutralRightClickX, kNeutralRightClickY, 2, out_events);
            return;
        }
        if ((eff.buttons_down & Btn::A) != 0u) {
            if (pending_snap_hover_.active) {
                pending_snap_hover_.click_after_arrive = true;
            } else if (snapped_target_id_ != 0 || pointer_visible_) {
                sync_and_click_focused(ui, 0, out_events);
            } else if (!ui.targets.empty()) {
                const auto& t = ui.targets.front();
                const bool skip_neutral = (t.id <= -100);
                begin_snap_hover(t.id, t.hit_x(), t.hit_y(), false, out_events, skip_neutral);
            } else {
                emit_or_defer_pcc_click(ptr_x_, ptr_y_, 0, ui.is_hover_event_running, out_events);
            }
        }
        return;
    }

    // Pure focus dismiss (ZL) in NormalHub: clears focus/pointer & moves mouse to (0,0) without right-clicking.
    if ((eff.buttons_down & Btn::ZL) != 0u &&
        (snapped_target_id_ != 0 || pointer_visible_ || pending_snap_hover_.active)) {
        cancel_pending_click(out_events);
        snapped_target_id_ = 0;
        pointer_visible_ = false;
        pending_snap_hover_ = PendingSnapHover{};
        ptr_x_ = kNeutralRightClickX;
        ptr_y_ = kNeutralRightClickY;
        emit_mouse_move(kNeutralRightClickX, kNeutralRightClickY, out_events);
        return;
    }

    // Dedicated Menko challenge (X) in NormalHub: triggers PictureCallCommon trigger=2 (CE0647)
    // ONLY when CE0647 is armed and focused heroine Pic #20..25 has has_right_click == true.
    if (!ui.is_picture_input_disabled && ui.can_menko_challenge &&
        snapped_target_id_ >= 20 && snapped_target_id_ <= 25 &&
        (eff.buttons_down & Btn::X) != 0u) {
        bool has_rc = false;
        for (const auto& t : ui.targets) {
            if (t.id == snapped_target_id_) {
                has_rc = t.has_right_click;
                break;
            }
        }
        if (has_rc) {
            pending_snap_hover_ = PendingSnapHover{};
            sync_and_click_focused(ui, 2, out_events);
            return;
        }
    }

    // Bug 3: L / R skill-tab wheel strictly gated on CE0120's exact 14-switch guard (`can_switch_skill_tab`).
    if (ui.can_switch_skill_tab) {
        if ((eff.buttons_down & Btn::L) != 0u) {
            cancel_pending_click(out_events);
            if (snapped_target_id_ <= -10 && snapped_target_id_ >= -14) {
                ptr_x_ = 195.0f;
                ptr_y_ = 378.0f;
                snapped_target_id_ = -10;
                emit_mouse_move(ptr_x_, ptr_y_, out_events);
            }
            out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0,
                                                  ptr_x_, ptr_y_, 0.0f, -120.0f});
            return;
        }
        if ((eff.buttons_down & Btn::R) != 0u) {
            cancel_pending_click(out_events);
            if (snapped_target_id_ <= -10 && snapped_target_id_ >= -14) {
                ptr_x_ = 195.0f;
                ptr_y_ = 378.0f;
                snapped_target_id_ = -10;
                emit_mouse_move(ptr_x_, ptr_y_, out_events);
            }
            out_events.push_back(mv::MvInputEvent{mv::MvInputEventKind::Wheel, 0, 0,
                                                  ptr_x_, ptr_y_, 0.0f, 120.0f});
            return;
        }
    }

    // Bug 3: Y quick-focus / cycle usable skill slots (`-10`..`-14`) in NormalHub when available;
    // when map_id == 10 || can_switch_skill_tab, pressing Y on an empty tab does nothing (never opens menu).
    if (!ui.is_picture_input_disabled && !ui.is_position_swap && !ui.is_skill_following &&
        (eff.buttons_down & Btn::Y) != 0u) {
        if (cycle_skill_slot(ui, out_events)) {
            return;
        }
    }

    // Dedicated hub / tutorial shortcuts (NOTE A4 locked: NO single-key shortcut for Time-Skip Pic #70!)
    const std::uint64_t rc_btn_mask =
        (ui.map_id == 10 || ui.can_switch_skill_tab) ? Btn::B : (Btn::B | Btn::Y);
    const bool hub_rc_shortcuts =
        !ui.is_picture_input_disabled &&
        (ui.hub_shortcuts_active || ui.map_id == 10 || ui.map_id == 26 || ui.map_id == 39);
    if (hub_rc_shortcuts) {
        if (ui.map_id == 10 && !ui.is_parallel_selector_active &&
            (eff.buttons_down & Btn::Plus) != 0u) {
            float px = 60.0f, py = 290.0f;
            (void)find_target_center(ui, 78, px, py);
            snapped_target_id_ = 0;
            pointer_visible_ = false;
            pending_snap_hover_ = PendingSnapHover{};
            ptr_x_ = px;
            ptr_y_ = py;
            mode_ = InputFocusMode::GamepadNav;
            start_synthetic_click(px, py, kTouchHoverSynthFrames, 0, true,
                                  ui.is_hover_event_running, out_events, true);
            return;
        }
        if ((eff.buttons_down & rc_btn_mask) != 0u) {
            emit_neutral_right_click_clearing_hover(ui, out_events);
            return;
        }
    } else if ((ui.is_parallel_selector_active || ui.map_id == 10) &&
               (eff.buttons_down & rc_btn_mask) != 0u) {
        cancel_pending_click(out_events);
        snapped_target_id_ = 0;
        pointer_visible_ = false;
        pending_snap_hover_ = PendingSnapHover{};
        ptr_x_ = kNeutralRightClickX;
        ptr_y_ = kNeutralRightClickY;
        emit_mouse_click_1f(kNeutralRightClickX, kNeutralRightClickY, 2, out_events);
        return;
    }

    if ((eff.buttons_down & Btn::A) != 0u) {
        if (pending_snap_hover_.active) {
            pending_snap_hover_.click_after_arrive = true;
        } else if (snapped_target_id_ != 0 || pointer_visible_) {
            sync_and_click_focused(ui, 0, out_events);
        } else if (!ui.targets.empty()) {
            // Snap to first target if player taps A before moving D-pad/stick
            const auto& t = ui.targets.front();
            const bool skip_neutral =
                (t.id <= -100 && (ui.is_picture_input_disabled || is_placement));
            begin_snap_hover(t.id, t.hit_x(), t.hit_y(), false, out_events, skip_neutral);
        } else {
            pulse_key_1f(13, out_events);
        }
    }
}

void SwitchInputFusion::reconcile_post_step_ui(const mv::MvUiInputState& ui) noexcept {
    if (!ui.is_map_scene || ui.is_choice_or_menu || ui.has_closing_modal_window ||
        ui.is_message_busy || ui.has_blocking_message_window ||
        ui.has_active_dialogue_session || ui.is_screen_fading ||
        ui.is_scene_changing ||
        is_discrete_no_cursor_mode(ui.gameplay_mode)) {
        pointer_visible_ = false;
    }
    if (snapped_target_id_ != 0) {
        bool still_present = false;
        for (const auto& t : ui.targets) {
            if (t.id == snapped_target_id_) {
                still_present = true;
                break;
            }
        }
        if (!still_present) {
            snapped_target_id_ = 0;
        } else if (!pending_snap_hover_.active) {
            float tx = 0.0f, ty = 0.0f;
            if (find_target_center(ui, snapped_target_id_, tx, ty)) {
                ptr_x_ = std::clamp(tx, kMinX, kMaxX);
                ptr_y_ = std::clamp(ty, kMinY, kMaxY);
            }
        }
    }
}

CursorRenderState SwitchInputFusion::cursor_state(int active_cursor_icon) const noexcept {
    CursorRenderState st{};
    st.visible = pointer_visible_ && !cursor_parked_;
    st.icon_index = std::clamp(active_cursor_icon, 1, MvDeko3dRenderer::kCursorIconCount);
    st.logical_x = ptr_x_;
    st.logical_y = ptr_y_;
    return st;
}

} // namespace winter::app
