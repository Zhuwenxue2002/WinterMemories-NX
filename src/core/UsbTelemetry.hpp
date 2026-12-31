#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

namespace winter {

/** Structured failure domain for the dedicated read-only diagnostic error ring. */
enum class TelemetryErrorDomain : std::uint8_t {
    Engine = 0,
    Audio = 1,
    Gpu = 2,
    Font = 3,
    Save = 4,
    Pool = 5,
    App = 6,
};

[[nodiscard]] const char* telemetry_error_domain_name(TelemetryErrorDomain domain) noexcept;

/** Whitelisted read-only ONX1 USB telemetry commands (zero write/control/input opcodes exist). */
enum class UsbTelemetryCmd : std::uint8_t {
    Ping = 'P',
    Snapshot = 'S',
    Logs = 'L',
    DrainLogs = 'D',
    Errors = 'E',
};

using UsbTelemetryCommand = UsbTelemetryCmd;

enum class UsbTelemetryParseError : std::uint8_t {
    TooShort = 0,
    BadMagic = 1,
    UnknownOpcode = 2,
};

/** Fixed 256-byte in-memory log ring slot (256 slots = 64 KiB). */
struct TelemetryLogSlot {
    std::uint64_t seq = 0u;
    std::uint32_t ts_ms = 0u;
    std::uint8_t level = 0u;
    char tag[16]{};
    char msg[224]{};
};
static_assert(sizeof(TelemetryLogSlot) == 256u, "TelemetryLogSlot must remain 256 bytes");

/** Fixed-size structured failure event (64 slots ~= 15 KiB, isolated from info-log churn). */
struct TelemetryErrorEvent {
    static constexpr std::uint16_t kFlagNone = 0u;
    static constexpr std::uint16_t kFlagUnavailable = 1u << 0;
    static constexpr std::uint16_t kFlagPermanent = 1u << 1;
    static constexpr std::uint16_t kFlagCancelled = 1u << 2;
    static constexpr std::uint16_t kFlagRetrying = 1u << 3;
    static constexpr std::uint16_t kFlagException = 1u << 4;

    std::uint64_t seq = 0u;
    std::int64_t code = 0;
    std::uint32_t ts_ms = 0u;
    std::int32_t subcode = 0;
    std::uint16_t fail_count = 0u;
    std::uint16_t flags = 0u;
    TelemetryErrorDomain domain = TelemetryErrorDomain::App;
    char subject[64]{};
    char detail[144]{};
};

struct TelemetrySnapshot {
    std::uint64_t uptime_ms = 0u;
    std::uint32_t fps_x10 = 0u;
    std::uint32_t frame_ms_avg_x10 = 0u;
    std::uint32_t frame_ms_max_x10 = 0u;
    std::uint32_t gpu_live_textures = 0u;
    std::uint64_t gpu_vram_used_bytes = 0u;
    std::uint32_t audio_active_voices = 0u;
    std::uint32_t script_line = 0u;
    std::uint8_t memory_mode = 0u; // 0 = Applet, 1 = FullApplication
    std::uint8_t scene_depth = 0u;
    char active_scene[24]{};
    char active_game_id[48]{};
    bool usb_ready = false;
    std::uint64_t usb_rx_cmds = 0u;
    std::uint64_t usb_tx_errors = 0u;

    void set_active_scene(std::string_view v) noexcept;
    void set_active_game_id(std::string_view v) noexcept;
};

/** Parses an ONX1 host-to-device request frame ("ONX" + 1-byte whitelisted read-only opcode). */
[[nodiscard]] std::expected<UsbTelemetryCmd, UsbTelemetryParseError>
parse_usb_command(std::span<const std::uint8_t> rx) noexcept;

/** Encodes the 12-byte little-endian ONXR reply header ("ONXR" + LE32 cmd_echo + LE32 payload_len). */
void encode_reply_header(std::span<std::uint8_t, 12> dst, std::uint32_t cmd_echo,
                         std::uint32_t payload_len) noexcept;

/**
 * Default-OFF, pure in-memory, privacy-sanitized, strictly read-only ONX1 USB telemetry.
 * Zero SD card writes; zero locks or allocations on record/update fast paths when disabled.
 * On Switch (__SWITCH__), runs a dedicated UEvent-interruptible usbComms* service thread.
 */
class UsbTelemetry {
  public:
    using LogSlot = TelemetryLogSlot;
    using ErrorEvent = TelemetryErrorEvent;

    static constexpr std::size_t kLogCapacity = 256u;
    static constexpr std::size_t kErrorCapacity = 64u;
    static constexpr std::uint32_t kMaxPayloadBytes = 128u * 1024u;
    static constexpr std::size_t kReplyHeaderBytes = 12u;
    static constexpr std::size_t kCmdFrameBytes = 4u;

    // Switch Core 1 background worker scheduling, backoff & idle recycle policy (B7)
    static constexpr int kWorkerPreferredCore = 1; // Core 0 = Deko3D/JS, Core 1 = BG/USB, Core 2 = Audren
    static constexpr std::uint64_t kPollNs = 200'000'000ULL;
    static constexpr std::uint64_t kSleepSliceNs = 250'000'000ULL;
    static constexpr std::uint64_t kDisconnectedMinBackoffNs = 300'000'000ULL;
    static constexpr std::uint64_t kDisconnectedMaxBackoffNs = 2'000'000'000ULL;
    static constexpr std::uint64_t kMinIdleRecycleIntervalNs = 10'000'000'000ULL;
    static constexpr std::uint32_t kRecycleErrorThreshold = 3u;

    // Pure deterministic worker policy helpers (used on Switch and unit-tested on host)
    [[nodiscard]] static constexpr int preferred_worker_core(std::size_t slot_hint) noexcept {
        return ((slot_hint & 1u) == 0u) ? 1 : 2;
    }
    [[nodiscard]] static constexpr std::uint64_t
    next_unattached_backoff_ns(std::uint64_t current_ns) noexcept {
        if (current_ns < kDisconnectedMinBackoffNs) {
            return kDisconnectedMinBackoffNs;
        }
        const std::uint64_t doubled =
            (current_ns <= (kDisconnectedMaxBackoffNs / 2ULL)) ? (current_ns * 2ULL)
                                                               : kDisconnectedMaxBackoffNs;
        return (doubled < kDisconnectedMaxBackoffNs) ? doubled : kDisconnectedMaxBackoffNs;
    }
    [[nodiscard]] static constexpr bool
    should_recycle_on_io_error(std::uint32_t consecutive_io_errors, bool had_active_rx,
                               std::uint64_t elapsed_since_recycle_ns) noexcept {
        return consecutive_io_errors >= kRecycleErrorThreshold &&
               (had_active_rx || elapsed_since_recycle_ns >= kMinIdleRecycleIntervalNs);
    }
    [[nodiscard]] static constexpr std::uint64_t
    next_sleep_slice_ns(std::uint64_t remaining_ns) noexcept {
        return (remaining_ns < kSleepSliceNs) ? remaining_ns : kSleepSliceNs;
    }

    static constexpr std::uint16_t kFlagNone = TelemetryErrorEvent::kFlagNone;
    static constexpr std::uint16_t kFlagUnavailable = TelemetryErrorEvent::kFlagUnavailable;
    static constexpr std::uint16_t kFlagPermanent = TelemetryErrorEvent::kFlagPermanent;
    static constexpr std::uint16_t kFlagCancelled = TelemetryErrorEvent::kFlagCancelled;
    static constexpr std::uint16_t kFlagRetrying = TelemetryErrorEvent::kFlagRetrying;
    static constexpr std::uint16_t kFlagException = TelemetryErrorEvent::kFlagException;

    static UsbTelemetry& instance() noexcept;

    /** LogSinkFn adapter for winter::set_log_sink(). */
    static void log_sink(int level, const char* tag, const char* msg) noexcept;

    UsbTelemetry(const UsbTelemetry&) = delete;
    UsbTelemetry& operator=(const UsbTelemetry&) = delete;

    [[nodiscard]] bool is_enabled() const noexcept {
        return enabled_.load(std::memory_order_acquire);
    }
    void set_enabled(bool enabled) noexcept;

    /**
     * Enables/disables the Switch usbComms* read-only telemetry daemon with UEvent wakeup.
     * On host builds this simply toggles in-memory capture state and attaches/detaches log_sink.
     */
    bool set_usb_service_enabled(bool enabled, bool full_ram_mode = true) noexcept;

    /** Signals the Switch USB daemon to wake & recycle usbComms immediately after resume. */
    void notify_platform_resume() noexcept;
    void notify_resume() noexcept { notify_platform_resume(); }
    [[nodiscard]] std::uint64_t resume_generation() const noexcept {
        return resume_gen_.load(std::memory_order_acquire);
    }

    void set_usb_ready(bool ready) noexcept;
    [[nodiscard]] bool is_usb_ready() const noexcept {
        return usb_ready_.load(std::memory_order_acquire);
    }

    void note_usb_rx_cmd() noexcept;
    void note_usb_tx_error() noexcept;
    void reset_usb_session_counters() noexcept;
    [[nodiscard]] std::uint64_t usb_rx_cmds() const noexcept {
        return usb_rx_cmds_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t usb_tx_errors() const noexcept {
        return usb_tx_errors_.load(std::memory_order_acquire);
    }

    /** Records a privacy-sanitized log line into the 256-slot ring (no-op when disabled). */
    void record_log(int level, std::string_view tag, std::string_view msg) noexcept;

    /** Records a structured failure event into the 64-slot error ring (no-op when disabled). */
    void record_error(TelemetryErrorDomain domain, std::int64_t code, std::string_view subject,
                      std::string_view detail, std::int32_t subcode = 0,
                      std::uint16_t fail_count = 0u, std::uint16_t flags = 0u) noexcept;

    /** Updates the live runtime health snapshot (no-op when disabled). */
    void update_snapshot(const TelemetrySnapshot& snapshot) noexcept;

    /** Formats buffered logs as JSONL; drain_incremental=true advances the monotonic 'D' cursor. */
    [[nodiscard]] std::string format_logs_jsonl(bool drain_incremental);

    /** Formats the 64-slot structured failure ring as a compact JSON array. */
    [[nodiscard]] std::string format_errors_json() const;

    /** Formats the latest live health snapshot as compact JSON. */
    [[nodiscard]] std::string format_snapshot_json() const;

    /** Monotonically advances the 'D' incremental drain cursor after USB TX succeeds. */
    void commit_drain_cursor(std::uint64_t seq) noexcept;

    /** Strictly read-only ONX1 command dispatcher; unknown opcodes never mutate state. */
    [[nodiscard]] std::string dispatch_read_only_command(std::span<const std::uint8_t> rx,
                                                         std::uint32_t& out_cmd_echo);

    /** Transactional ONX1 dispatcher overload deferring drain cursor commit until TX succeeds. */
    [[nodiscard]] std::string dispatch_read_only_command(std::span<const std::uint8_t> rx,
                                                         std::uint32_t& out_cmd_echo,
                                                         std::uint64_t* out_pending_drain_cursor);

    /** Deterministic host unit-test reset (disables telemetry and clears all rings/cursors). */
    void reset_for_test() noexcept;

  private:
    struct SwitchWorker;

    UsbTelemetry() noexcept;
    ~UsbTelemetry();

    [[nodiscard]] std::uint64_t elapsed_ms_now() const noexcept;
    [[nodiscard]] std::string format_logs_jsonl_impl(bool drain_incremental,
                                                     std::uint64_t* out_pending_drain_cursor);

    std::atomic<bool> enabled_{false};
    std::atomic<bool> usb_ready_{false};
    std::atomic<std::uint64_t> usb_rx_cmds_{0u};
    std::atomic<std::uint64_t> usb_tx_errors_{0u};
    std::atomic<std::uint64_t> resume_gen_{0u};

    mutable std::mutex mutex_;
    std::chrono::steady_clock::time_point start_tp_{};
    std::array<LogSlot, kLogCapacity> logs_{};
    std::uint64_t next_log_seq_ = 1u;
    std::size_t log_head_ = 0u;
    std::size_t log_count_ = 0u;
    std::uint64_t drain_cursor_seq_ = 0u;

    std::array<ErrorEvent, kErrorCapacity> errors_{};
    std::uint64_t next_error_seq_ = 1u;
    std::size_t error_head_ = 0u;
    std::size_t error_count_ = 0u;

    TelemetrySnapshot snapshot_{};
    mutable std::mutex worker_mutex_;
    std::unique_ptr<SwitchWorker> switch_worker_;
};

} // namespace winter
