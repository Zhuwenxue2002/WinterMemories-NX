#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#ifdef __SWITCH__
#include <switch.h>
#include <vector>
#endif

namespace winter::platform {

struct InputFrame {
    std::uint64_t buttons_down = 0u;
    std::uint64_t buttons_held = 0u;
    float stick_lx = 0.0f; // [-1, 1] (-1 = left, +1 = right)
    float stick_ly = 0.0f; // [-1, 1] screen-space Y (-1 = up, +1 = down)
    float stick_rx = 0.0f; // [-1, 1] (-1 = left, +1 = right)
    float stick_ry = 0.0f; // [-1, 1] screen-space Y (-1 = up, +1 = down)

    // Normalized 1280x720 logical UI touch coordinates
    bool touch_down = false;
    bool touch_just_pressed = false;
    bool touch_just_released = false;
    bool touch_tapped = false;
    float touch_x = 0.0f;
    float touch_y = 0.0f;
    float touch_dx = 0.0f;
    float touch_dy = 0.0f;
};

struct SystemStatus {
    int battery_pct = 100;
    bool is_charging = false;
    bool is_docked = false;
    char clock_hhmm[16] = "00:00";
};

struct RawTouchContact {
    std::int32_t finger_id = -1;
    float x = 0.0f;
    float y = 0.0f;
};

struct RawTouchSample {
    static constexpr std::size_t kMaxContacts = 4u;
    std::uint64_t sampling_number = 0u;
    std::uint32_t count = 0u;
    RawTouchContact contacts[kMaxContacts]{};
};

// Manages Switch Applet Full-RAM detection, appletLockExit/UnlockExit safe teardown,
// SuspendHomeSleepNotify focus callbacks, unfocused Core 0 sleep throttling,
// live 720p/1080p Dock/Undock notifications, controller + 720p touch polling, and 1 Hz psm telemetry.
class AppletLifecycle {
public:
    static constexpr float kMinDtSec = 0.0005f;
    static constexpr float kMaxDtSec = 0.05f;
    static constexpr std::uint64_t kUnfocusedSleepNs = 16'666'667ULL;
    static constexpr std::size_t kTouchStateCapacity = 17u; // Horizon HID touch LIFO depth
    static constexpr float kTapMaxDragPx = 18.0f;

    AppletLifecycle() = default;
    ~AppletLifecycle();

    AppletLifecycle(const AppletLifecycle&) = delete;
    AppletLifecycle& operator=(const AppletLifecycle&) = delete;

    bool init();
    void shutdown();

    bool step_frame(float& out_clamped_dt, InputFrame& out_input);

    // Yields Core 0 (~16.67 ms) while unfocused so the main loop never busy-spins at 100% CPU.
    void sleep_when_unfocused() const noexcept;

    // Clamps frame delta time (notably post-sleep / post-Home resume spikes) to <= 0.05 s.
    static constexpr float clamp_frame_dt(float raw_dt) noexcept {
        if (!(raw_dt > 0.0f)) {
            return 1.0f / 60.0f;
        }
        return (raw_dt < kMinDtSec) ? kMinDtSec
                                    : ((raw_dt > kMaxDtSec) ? kMaxDtSec : raw_dt);
    }

    bool is_initialized() const noexcept { return initialized_; }
    bool is_full_ram_mode() const noexcept { return full_ram_mode_; }
    bool is_focused() const noexcept { return focused_.load(std::memory_order_acquire); }
    void set_cpu_boost(bool enabled) noexcept;
    [[nodiscard]] bool is_cpu_boost_active() const noexcept {
        return cpu_boost_active_.load(std::memory_order_acquire);
    }
    std::uint64_t resume_generation() const noexcept {
        return resume_gen_.load(std::memory_order_acquire);
    }

    bool consume_display_mode_changed(int& out_phys_w, int& out_phys_h);
    void current_display_size(int& out_phys_w, int& out_phys_h) const noexcept;
    const SystemStatus& system_status() const noexcept { return status_; }

    // Platform-agnostic touch LIFO processor (finger_id tracking + inter-frame tap synthesis),
    // touch LIFO watermark drainer (init & resume/focus-regain guard against phantom taps),
    // analog stick normalizer (libnx +Y=up -> screen-space -1=up, +1=down), and
    // wake-from-sleep/HOME button guard; used directly on Switch and unit-tested on host.
    void drain_touch_samples(const RawTouchSample* samples, std::size_t count) noexcept;
    [[nodiscard]] std::uint64_t last_touch_sampling_number() const noexcept {
        return last_touch_sampling_number_;
    }
    void process_touch_samples(const RawTouchSample* samples, std::size_t count,
                               InputFrame& out_input) noexcept;
    bool apply_pad_resume_guard(std::uint64_t raw_down, std::uint64_t raw_held,
                                InputFrame& out_input) noexcept;
    [[nodiscard]] static float normalize_stick_axis(std::int32_t raw) noexcept;
    static void apply_raw_sticks(std::int32_t lx, std::int32_t ly,
                                 std::int32_t rx, std::int32_t ry,
                                 InputFrame& out_input) noexcept;

#ifndef __SWITCH__
    // Host testing helpers for verifying focus/dock/resume/dt/cpu-boost transitions deterministically.
    void set_host_focused(bool focused) noexcept {
        focused_.store(focused, std::memory_order_release);
        if (!focused) {
            set_cpu_boost(false);
            was_unfocused_step_ = true;
            suppress_buttons_until_release_ = true;
            prev_touch_active_ = false;
            active_finger_id_ = -1;
        }
    }
    void set_host_full_ram_mode(bool full_ram) noexcept {
        full_ram_mode_ = full_ram;
        if (!full_ram) {
            set_cpu_boost(false);
        }
    }
    [[nodiscard]] std::uint64_t cpu_boost_enable_count() const noexcept {
        return cpu_boost_enable_count_;
    }
    [[nodiscard]] std::uint64_t cpu_boost_disable_count() const noexcept {
        return cpu_boost_disable_count_;
    }
    void trigger_host_resume_for_test() noexcept {
        resume_gen_.fetch_add(1u, std::memory_order_acq_rel);
        suppress_buttons_until_release_ = true;
        prev_touch_active_ = false;
        active_finger_id_ = -1;
    }
    void set_host_docked(bool docked) noexcept {
        phys_w_.store(docked ? 1920 : 1280, std::memory_order_release);
        phys_h_.store(docked ? 1080 : 720, std::memory_order_release);
        display_dirty_.store(true, std::memory_order_release);
    }
#endif

private:
#ifdef __SWITCH__
    static void on_applet_hook(AppletHookType hook, void* param);
    void drain_switch_touch_lifo() noexcept;
    AppletHookCookie hook_cookie_{};
    PadState pad_{};
    std::vector<HidTouchScreenState> touch_states_;
    bool exit_locked_ = false;
    bool focus_notify_enabled_ = false;
    bool psm_ready_ = false;
#endif
    bool initialized_ = false;
    bool full_ram_mode_ = true;
    std::atomic<bool> focused_{true};
    std::atomic<bool> saw_focus_loss_{false};
    std::atomic<bool> cpu_boost_active_{false};
    std::atomic<bool> display_dirty_{false};
    std::atomic<int> phys_w_{1280};
    std::atomic<int> phys_h_{720};
    std::atomic<std::uint64_t> resume_gen_{0u};
#ifndef __SWITCH__
    std::uint64_t cpu_boost_enable_count_ = 0u;
    std::uint64_t cpu_boost_disable_count_ = 0u;
#endif

    std::uint64_t last_tick_ = 0u;
    std::uint64_t last_status_tick_ = 0u;
    std::uint64_t last_seen_resume_gen_ = 0u;
    std::uint64_t last_touch_sampling_number_ = 0u;
    bool was_unfocused_step_ = false;
    bool suppress_buttons_until_release_ = false;

    bool prev_touch_active_ = false;
    std::int32_t active_finger_id_ = -1;
    float touch_start_x_ = 0.0f;
    float touch_start_y_ = 0.0f;
    float prev_touch_x_ = 0.0f;
    float prev_touch_y_ = 0.0f;
    float touch_max_drag_sq_ = 0.0f;

    SystemStatus status_{};
};

} // namespace winter::platform
