#include "platform/AppletLifecycle.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

#ifndef __SWITCH__
#include <chrono>
#include <thread>
#endif

namespace winter::platform {

AppletLifecycle::~AppletLifecycle() {
    shutdown();
}

#ifdef __SWITCH__
void AppletLifecycle::on_applet_hook(AppletHookType hook, void* param) {
    auto* self = static_cast<AppletLifecycle*>(param);
    if (!self) return;

    if (hook == AppletHookType_OnFocusState) {
        const bool in_focus = (appletGetFocusState() == AppletFocusState_InFocus);
        self->focused_.store(in_focus, std::memory_order_release);
        if (!in_focus) {
            self->saw_focus_loss_.store(true, std::memory_order_release);
            if (self->cpu_boost_active_.exchange(false, std::memory_order_acq_rel)) {
                (void)appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
            }
        }
    } else if (hook == AppletHookType_OnOperationMode) {
        const bool docked = (appletGetOperationMode() == AppletOperationMode_Console);
        self->phys_w_.store(docked ? 1920 : 1280, std::memory_order_release);
        self->phys_h_.store(docked ? 1080 : 720, std::memory_order_release);
        self->display_dirty_.store(true, std::memory_order_release);
    } else if (hook == AppletHookType_OnResume) {
        self->resume_gen_.fetch_add(1u, std::memory_order_acq_rel);
        const bool in_focus = (appletGetFocusState() == AppletFocusState_InFocus);
        self->focused_.store(in_focus, std::memory_order_release);
        if (!in_focus && self->cpu_boost_active_.exchange(false, std::memory_order_acq_rel)) {
            (void)appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        }
    } else if (hook == AppletHookType_OnExitRequest) {
        if (self->cpu_boost_active_.exchange(false, std::memory_order_acq_rel)) {
            (void)appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        }
    }
}

void AppletLifecycle::drain_switch_touch_lifo() noexcept {
    if (touch_states_.size() < kTouchStateCapacity) {
        touch_states_.resize(kTouchStateCapacity);
    }
    const std::size_t n_states = std::min<std::size_t>(
        hidGetTouchScreenStates(touch_states_.data(), static_cast<s32>(touch_states_.size())),
        touch_states_.size());
    for (std::size_t i = 0u; i < n_states; ++i) {
        if (touch_states_[i].sampling_number > last_touch_sampling_number_) {
            last_touch_sampling_number_ = touch_states_[i].sampling_number;
        }
    }
    prev_touch_active_ = false;
    active_finger_id_ = -1;
    touch_max_drag_sq_ = 0.0f;
}
#endif

bool AppletLifecycle::init() {
    if (initialized_) return true;

#ifdef __SWITCH__
    const AppletType at = appletGetAppletType();
    full_ram_mode_ = (at == AppletType_Application || at == AppletType_SystemApplication);

    // Delay forced termination on HOME->X so main loop exits cleanly and flushes saves/GPU/audren.
    exit_locked_ = R_SUCCEEDED(appletLockExit());

    // Mandatory on Horizon OS so OnFocusState fires before HOME/sleep suspension.
    focus_notify_enabled_ = R_SUCCEEDED(
        appletSetFocusHandlingMode(AppletFocusHandlingMode_SuspendHomeSleepNotify));
    focused_.store(appletGetFocusState() == AppletFocusState_InFocus, std::memory_order_release);

    // Enable native 30s Capture-button video recording in Full-RAM Application mode
    // (paired with control.nacp VideoCapture=1 Manual; allocates 96 MiB TransferMemory
    // cleanly from application heap and auto-frees inside appletExit, zero AM crash).
    if (full_ram_mode_) {
        if (R_SUCCEEDED(appletInitializeGamePlayRecording())) {
            (void)appletSetGamePlayRecordingState(true);
        }
    }

    const bool docked = (appletGetOperationMode() == AppletOperationMode_Console);
    phys_w_.store(docked ? 1920 : 1280, std::memory_order_release);
    phys_h_.store(docked ? 1080 : 720, std::memory_order_release);
    status_.is_docked = docked;

    appletHook(&hook_cookie_, &AppletLifecycle::on_applet_hook, this);

    padConfigureInput(8, HidNpadStyleSet_NpadStandard);
    padInitializeAny(&pad_);
    hidInitializeTouchScreen();
    touch_states_.resize(kTouchStateCapacity);
    last_touch_sampling_number_ = 0u;
    // Drain pre-launch HOME menu touch LIFO entries so tapping the app icon never replays a
    // phantom Frame 1 touch click (mirrors the HOME/sleep resume guard in step_frame()).
    drain_switch_touch_lifo();
    saw_focus_loss_.store(false, std::memory_order_release);
    last_seen_resume_gen_ = resume_gen_.load(std::memory_order_acquire);
    was_unfocused_step_ = false;
    suppress_buttons_until_release_ = false;

    psm_ready_ = R_SUCCEEDED(psmInitialize());
    cpu_boost_active_.store(false, std::memory_order_release);
    last_tick_ = armGetSystemTick();
    last_status_tick_ = 0u;
    initialized_ = true;
    return true;
#else
    full_ram_mode_ = true;
    focused_.store(true, std::memory_order_release);
    cpu_boost_active_.store(false, std::memory_order_release);
    cpu_boost_enable_count_ = 0u;
    cpu_boost_disable_count_ = 0u;
    phys_w_.store(1280, std::memory_order_release);
    phys_h_.store(720, std::memory_order_release);
    status_.is_docked = false;
    saw_focus_loss_.store(false, std::memory_order_release);
    last_touch_sampling_number_ = 0u;
    last_seen_resume_gen_ = resume_gen_.load(std::memory_order_acquire);
    was_unfocused_step_ = false;
    suppress_buttons_until_release_ = false;
    prev_touch_active_ = false;
    active_finger_id_ = -1;
    touch_max_drag_sq_ = 0.0f;
    initialized_ = true;
    return true;
#endif
}

void AppletLifecycle::set_cpu_boost(bool enabled) noexcept {
    if (!enabled) {
        if (cpu_boost_active_.exchange(false, std::memory_order_acq_rel)) {
#ifdef __SWITCH__
            (void)appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
#else
            ++cpu_boost_disable_count_;
#endif
        }
        return;
    }

    if (!initialized_ || !full_ram_mode_ || !focused_.load(std::memory_order_acquire)) {
        return;
    }
    if (cpu_boost_active_.load(std::memory_order_acquire)) {
        return;
    }

#ifdef __SWITCH__
    if (R_SUCCEEDED(appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad))) {
        cpu_boost_active_.store(true, std::memory_order_release);
        // Re-verify focus in case a focus-loss callback raced with the IPC call.
        if (!focused_.load(std::memory_order_acquire) &&
            cpu_boost_active_.exchange(false, std::memory_order_acq_rel)) {
            (void)appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        }
    }
#else
    cpu_boost_active_.store(true, std::memory_order_release);
    ++cpu_boost_enable_count_;
#endif
}

void AppletLifecycle::shutdown() {
    set_cpu_boost(false);
    if (!initialized_) return;
#ifdef __SWITCH__
    if (psm_ready_) {
        psmExit();
        psm_ready_ = false;
    }
    appletUnhook(&hook_cookie_);
    if (exit_locked_) {
        appletUnlockExit();
        exit_locked_ = false;
    }
    touch_states_.clear();
    focus_notify_enabled_ = false;
#endif
    initialized_ = false;
}

void AppletLifecycle::sleep_when_unfocused() const noexcept {
    if (is_focused()) return;
#ifdef __SWITCH__
    svcSleepThread(kUnfocusedSleepNs);
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
#endif
}

void AppletLifecycle::current_display_size(int& out_phys_w, int& out_phys_h) const noexcept {
    out_phys_w = phys_w_.load(std::memory_order_acquire);
    out_phys_h = phys_h_.load(std::memory_order_acquire);
}

bool AppletLifecycle::consume_display_mode_changed(int& out_phys_w, int& out_phys_h) {
    if (!display_dirty_.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }
    current_display_size(out_phys_w, out_phys_h);
    status_.is_docked = (out_phys_w >= 1920);
    return true;
}

void AppletLifecycle::drain_touch_samples(const RawTouchSample* samples,
                                          std::size_t count) noexcept {
    if (samples && count > 0u) {
        const std::size_t capped = std::min(count, kTouchStateCapacity);
        for (std::size_t i = 0u; i < capped; ++i) {
            if (samples[i].sampling_number > last_touch_sampling_number_) {
                last_touch_sampling_number_ = samples[i].sampling_number;
            }
        }
    }
    prev_touch_active_ = false;
    active_finger_id_ = -1;
    touch_max_drag_sq_ = 0.0f;
}

void AppletLifecycle::process_touch_samples(const RawTouchSample* samples, std::size_t count,
                                            InputFrame& out_input) noexcept {
    if (!samples || count == 0u) {
        if (prev_touch_active_) {
            out_input.touch_down = true;
            out_input.touch_x = prev_touch_x_;
            out_input.touch_y = prev_touch_y_;
        }
        return;
    }

    // Collect indices of samples newer than `last_touch_sampling_number_` and sort chronologically.
    std::size_t order[kTouchStateCapacity]{};
    std::size_t n_new = 0u;
    const std::size_t capped = std::min(count, kTouchStateCapacity);
    for (std::size_t i = 0u; i < capped; ++i) {
        if (samples[i].sampling_number > last_touch_sampling_number_) {
            order[n_new++] = i;
        }
    }
    if (n_new == 0u) {
        if (prev_touch_active_) {
            out_input.touch_down = true;
            out_input.touch_x = prev_touch_x_;
            out_input.touch_y = prev_touch_y_;
        }
        return;
    }
    for (std::size_t i = 1u; i < n_new; ++i) {
        const std::size_t key_idx = order[i];
        const std::uint64_t key_sn = samples[key_idx].sampling_number;
        std::size_t j = i;
        while (j > 0u && samples[order[j - 1u]].sampling_number > key_sn) {
            order[j] = order[j - 1u];
            --j;
        }
        order[j] = key_idx;
    }

    bool saw_press = false;
    bool saw_release = false;
    bool saw_tap = false;
    float release_x = prev_touch_x_;
    float release_y = prev_touch_y_;
    float tap_x = prev_touch_x_;
    float tap_y = prev_touch_y_;
    float frame_dx = 0.0f;
    float frame_dy = 0.0f;

    for (std::size_t k = 0u; k < n_new; ++k) {
        const RawTouchSample& s = samples[order[k]];
        last_touch_sampling_number_ = s.sampling_number;
        const std::size_t n_contacts =
            std::min<std::size_t>(static_cast<std::size_t>(s.count), RawTouchSample::kMaxContacts);

        if (active_finger_id_ < 0) {
            if (n_contacts > 0u) {
                const RawTouchContact& c = s.contacts[0];
                active_finger_id_ = c.finger_id;
                prev_touch_active_ = true;
                touch_start_x_ = prev_touch_x_ = c.x;
                touch_start_y_ = prev_touch_y_ = c.y;
                touch_max_drag_sq_ = 0.0f;
                saw_press = true;
            }
        } else {
            const RawTouchContact* matched = nullptr;
            for (std::size_t ci = 0u; ci < n_contacts; ++ci) {
                if (s.contacts[ci].finger_id == active_finger_id_) {
                    matched = &s.contacts[ci];
                    break;
                }
            }
            if (matched) {
                frame_dx += (matched->x - prev_touch_x_);
                frame_dy += (matched->y - prev_touch_y_);
                prev_touch_x_ = matched->x;
                prev_touch_y_ = matched->y;
                const float ddx = matched->x - touch_start_x_;
                const float ddy = matched->y - touch_start_y_;
                touch_max_drag_sq_ = std::max(touch_max_drag_sq_, ddx * ddx + ddy * ddy);
            } else {
                saw_release = true;
                release_x = prev_touch_x_;
                release_y = prev_touch_y_;
                if (touch_max_drag_sq_ <= kTapMaxDragPx * kTapMaxDragPx) {
                    saw_tap = true;
                    tap_x = release_x;
                    tap_y = release_y;
                }
                active_finger_id_ = -1;
                prev_touch_active_ = false;
            }
        }
    }

    if (prev_touch_active_) {
        out_input.touch_down = true;
        out_input.touch_just_pressed = saw_press;
        out_input.touch_x = prev_touch_x_;
        out_input.touch_y = prev_touch_y_;
        out_input.touch_dx = frame_dx;
        out_input.touch_dy = frame_dy;
    } else if (saw_press && saw_release) {
        // Fast press+release completed inside a single frame (e.g. during a slow PNG decode):
        // emit clean `touch_tapped` (or release if dragged) so the click is never dropped!
        if (saw_tap) {
            out_input.touch_tapped = true;
            out_input.touch_x = tap_x;
            out_input.touch_y = tap_y;
        } else {
            out_input.touch_just_released = true;
            out_input.touch_x = release_x;
            out_input.touch_y = release_y;
        }
    } else if (saw_release) {
        out_input.touch_just_released = true;
        out_input.touch_tapped = saw_tap;
        out_input.touch_x = release_x;
        out_input.touch_y = release_y;
    }
}

bool AppletLifecycle::apply_pad_resume_guard(std::uint64_t raw_down, std::uint64_t raw_held,
                                             InputFrame& out_input) noexcept {
    const std::uint64_t cur_resume = resume_gen_.load(std::memory_order_acquire);
    if (was_unfocused_step_ || cur_resume != last_seen_resume_gen_) {
        was_unfocused_step_ = false;
        last_seen_resume_gen_ = cur_resume;
        suppress_buttons_until_release_ = true;
    }
    if (suppress_buttons_until_release_) {
        out_input.buttons_down = 0u;
        out_input.buttons_held = 0u;
        if (raw_held == 0u) {
            suppress_buttons_until_release_ = false;
        }
        return true;
    }
    out_input.buttons_down = raw_down;
    out_input.buttons_held = raw_held;
    return false;
}

float AppletLifecycle::normalize_stick_axis(std::int32_t raw) noexcept {
    constexpr float kDeadzone = 0.16f;
    const float f = std::clamp(static_cast<float>(raw) / 32767.0f, -1.0f, 1.0f);
    if (std::fabs(f) < kDeadzone) return 0.0f;
    return (f > 0.0f) ? ((f - kDeadzone) / (1.0f - kDeadzone))
                      : ((f + kDeadzone) / (1.0f - kDeadzone));
}

void AppletLifecycle::apply_raw_sticks(std::int32_t lx, std::int32_t ly,
                                       std::int32_t rx, std::int32_t ry,
                                       InputFrame& out_input) noexcept {
    // Libnx HidAnalogStickState uses Cartesian Y (+32767 = UP, -32767 = DOWN);
    // negate Y to match screen-space coordinates (-1 = UP, +1 = DOWN).
    const float ny_l = normalize_stick_axis(ly);
    const float ny_r = normalize_stick_axis(ry);
    out_input.stick_lx = normalize_stick_axis(lx);
    out_input.stick_ly = (ny_l == 0.0f) ? 0.0f : -ny_l;
    out_input.stick_rx = normalize_stick_axis(rx);
    out_input.stick_ry = (ny_r == 0.0f) ? 0.0f : -ny_r;
}

bool AppletLifecycle::step_frame(float& out_clamped_dt, InputFrame& out_input) {
    out_input = InputFrame{};
#ifdef __SWITCH__
    if (!appletMainLoop()) {
        set_cpu_boost(false);
        out_clamped_dt = 0.0f;
        return false;
    }

    const std::uint64_t now = armGetSystemTick();
    const std::uint64_t freq = armGetSystemTickFreq();
    const float raw_dt = (last_tick_ > 0u && now > last_tick_ && freq > 0u)
        ? (static_cast<float>(now - last_tick_) / static_cast<float>(freq))
        : (1.0f / 60.0f);
    last_tick_ = now;
    out_clamped_dt = clamp_frame_dt(raw_dt);

    // 1 Hz throttled psm battery + clock polling (zero per-frame IPC overhead).
    if (last_status_tick_ == 0u || (now - last_status_tick_) >= freq) {
        last_status_tick_ = now;
        status_.is_docked = (phys_w_.load(std::memory_order_relaxed) >= 1920);
        if (psm_ready_) {
            u32 pct = 100u;
            if (R_SUCCEEDED(psmGetBatteryChargePercentage(&pct))) {
                status_.battery_pct = static_cast<int>(std::min<u32>(pct, 100u));
            }
            PsmChargerType ct = PsmChargerType_Unconnected;
            if (R_SUCCEEDED(psmGetChargerType(&ct))) {
                status_.is_charging = (ct != PsmChargerType_Unconnected);
            }
        }
        const std::time_t t = std::time(nullptr);
        if (const std::tm* lt = std::localtime(&t)) {
            std::snprintf(status_.clock_hhmm, sizeof(status_.clock_hhmm),
                          "%02d:%02d", lt->tm_hour, lt->tm_min);
        }
    }

    if (!is_focused()) {
        set_cpu_boost(false);
        prev_touch_active_ = false;
        active_finger_id_ = -1;
        was_unfocused_step_ = true;
        suppress_buttons_until_release_ = true;
        sleep_when_unfocused();
        return true;
    }

    const bool sub_frame_focus_loss = saw_focus_loss_.exchange(false, std::memory_order_acq_rel);
    if (sub_frame_focus_loss) {
        was_unfocused_step_ = true;
    }
    const bool returning_from_bg =
        was_unfocused_step_ || (resume_gen_.load(std::memory_order_acquire) != last_seen_resume_gen_);

    padUpdate(&pad_);
    const bool guarded =
        apply_pad_resume_guard(padGetButtonsDown(&pad_), padGetButtons(&pad_), out_input);

    if (!guarded) {
        const HidAnalogStickState sl = padGetStickPos(&pad_, 0);
        const HidAnalogStickState sr = padGetStickPos(&pad_, 1);
        apply_raw_sticks(sl.x, sl.y, sr.x, sr.y, out_input);
    }

    if (returning_from_bg) {
        // Advance watermark past pre-sleep/HOME/focus-loss touch LIFO entries so stale taps never fire.
        drain_switch_touch_lifo();
        return true;
    }

    if (touch_states_.size() < kTouchStateCapacity) {
        touch_states_.resize(kTouchStateCapacity);
    }
    const std::size_t n_states = std::min<std::size_t>(
        hidGetTouchScreenStates(touch_states_.data(), static_cast<s32>(touch_states_.size())),
        touch_states_.size());

    RawTouchSample raw_samples[kTouchStateCapacity]{};
    for (std::size_t i = 0u; i < n_states; ++i) {
        const HidTouchScreenState& hs = touch_states_[i];
        raw_samples[i].sampling_number = static_cast<std::uint64_t>(hs.sampling_number);
        const std::size_t nc =
            std::min<std::size_t>(static_cast<std::size_t>(hs.count), RawTouchSample::kMaxContacts);
        raw_samples[i].count = static_cast<std::uint32_t>(nc);
        for (std::size_t ci = 0u; ci < nc; ++ci) {
            raw_samples[i].contacts[ci].finger_id = static_cast<std::int32_t>(hs.touches[ci].finger_id);
            raw_samples[i].contacts[ci].x = static_cast<float>(hs.touches[ci].x);
            raw_samples[i].contacts[ci].y = static_cast<float>(hs.touches[ci].y);
        }
    }
    process_touch_samples(raw_samples, n_states, out_input);
    return true;
#else
    out_clamped_dt = 1.0f / 60.0f;
    return false;
#endif
}

} // namespace winter::platform
