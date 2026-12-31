#include "core/UsbTelemetry.hpp"

#include "core/Endian.hpp"
#include "core/Log.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

#if defined(__SWITCH__)
#include <stop_token>
#include <switch.h>
#include <switch/runtime/devices/usb_comms.h>
#include <thread>
#endif

namespace winter {
namespace {

constexpr std::size_t utf8_valid_seq_len(std::string_view s, std::size_t pos) noexcept {
    if (pos >= s.size()) {
        return 0u;
    }
    const unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80u) {
        return 1u;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (pos + 1u < s.size()) {
            const unsigned char b1 = static_cast<unsigned char>(s[pos + 1u]);
            if ((b1 & 0xC0u) == 0x80u) {
                return 2u;
            }
        }
        return 0u;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (pos + 2u < s.size()) {
            const unsigned char b1 = static_cast<unsigned char>(s[pos + 1u]);
            const unsigned char b2 = static_cast<unsigned char>(s[pos + 2u]);
            const bool b1_ok = (b0 == 0xE0u) ? (b1 >= 0xA0u && b1 <= 0xBFu)
                             : (b0 == 0xEDu) ? (b1 >= 0x80u && b1 <= 0x9Fu)
                                             : ((b1 & 0xC0u) == 0x80u);
            if (b1_ok && (b2 & 0xC0u) == 0x80u) {
                return 3u;
            }
        }
        return 0u;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (pos + 3u < s.size()) {
            const unsigned char b1 = static_cast<unsigned char>(s[pos + 1u]);
            const unsigned char b2 = static_cast<unsigned char>(s[pos + 2u]);
            const unsigned char b3 = static_cast<unsigned char>(s[pos + 3u]);
            const bool b1_ok = (b0 == 0xF0u) ? (b1 >= 0x90u && b1 <= 0xBFu)
                             : (b0 == 0xF4u) ? (b1 >= 0x80u && b1 <= 0x8Fu)
                                             : ((b1 & 0xC0u) == 0x80u);
            if (b1_ok && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                return 4u;
            }
        }
        return 0u;
    }
    return 0u;
}

constexpr std::string_view trim_incomplete_utf8_tail(std::string_view s) noexcept {
    if (s.empty()) {
        return s;
    }
    std::size_t lead = s.size() - 1u;
    std::size_t cont = 0u;
    while (lead > 0u && cont < 3u && (static_cast<unsigned char>(s[lead]) & 0xC0u) == 0x80u) {
        --lead;
        ++cont;
    }
    const unsigned char b0 = static_cast<unsigned char>(s[lead]);
    std::size_t seq_len = 0u;
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        seq_len = 2u;
    } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
        seq_len = 3u;
    } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
        seq_len = 4u;
    } else {
        return s;
    }
    if (lead + seq_len <= s.size()) {
        return s;
    }
    return s.substr(0u, lead);
}

std::string sanitize_utf8_bytes(std::string_view s) {
    const std::string_view trimmed = trim_incomplete_utf8_tail(s);
    std::string out;
    out.reserve(trimmed.size());
    std::size_t i = 0u;
    while (i < trimmed.size()) {
        const std::size_t len = utf8_valid_seq_len(trimmed, i);
        if (len > 0u) {
            out.append(trimmed.data() + i, len);
            i += len;
        } else {
            out.push_back('?');
            ++i;
        }
    }
    return out;
}

constexpr std::size_t utf8_safe_prefix_len(std::string_view s, std::size_t max_bytes) noexcept {
    const std::size_t cut = std::min(s.size(), max_bytes);
    if (cut == 0u) {
        return 0u;
    }
    std::size_t lead = cut - 1u;
    while (lead > 0u && (static_cast<unsigned char>(s[lead]) & 0xC0u) == 0x80u) {
        --lead;
    }
    const unsigned char b = static_cast<unsigned char>(s[lead]);
    if ((b & 0xC0u) == 0x80u) {
        return lead;
    }
    std::size_t seq_len = 0u;
    if ((b & 0x80u) == 0u) {
        seq_len = 1u;
    } else if ((b & 0xE0u) == 0xC0u && b >= 0xC2u) {
        seq_len = 2u;
    } else if ((b & 0xF0u) == 0xE0u) {
        seq_len = 3u;
    } else if ((b & 0xF8u) == 0xF0u && b <= 0xF4u) {
        seq_len = 4u;
    } else {
        return lead;
    }
    if (lead + seq_len > cut) {
        return lead;
    }
    return lead + seq_len;
}

void copy_utf8_fixed(std::span<char> dst, std::string_view src) noexcept {
    if (dst.empty()) {
        return;
    }
    const std::size_t n = utf8_safe_prefix_len(src, dst.size() - 1u);
    if (n > 0u) {
        std::memcpy(dst.data(), src.data(), n);
    }
    dst[n] = '\0';
}

std::string_view fixed_str_view(const char* buf, std::size_t cap) noexcept {
    if (!buf || cap == 0u) {
        return {};
    }
    const void* nul = std::memchr(buf, '\0', cap);
    const std::size_t len =
        nul ? static_cast<std::size_t>(static_cast<const char*>(nul) - buf) : cap;
    return std::string_view(buf, len);
}

char to_ascii_lower(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

bool match_ci_at(std::string_view sv, std::size_t pos, std::string_view lit) noexcept {
    if (pos + lit.size() > sv.size()) {
        return false;
    }
    for (std::size_t i = 0u; i < lit.size(); ++i) {
        if (to_ascii_lower(sv[pos + i]) != to_ascii_lower(lit[i])) {
            return false;
        }
    }
    return true;
}

bool is_url_token_delim(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return u <= 0x20u || u == 0x7Fu || ch == '"' || ch == '\'' || ch == '<' || ch == '>' ||
           ch == ')' || ch == ']' || ch == '}';
}

std::string sanitize_embedded_urls(std::string_view input) {
    static constexpr std::array<std::string_view, 6> kSchemes = {
        "https://",
        "http://",
        "socks5h://",
        "socks5://",
        "smb://",
        "cifs://",
    };

    std::string out;
    out.reserve(input.size());
    std::size_t i = 0u;
    while (i < input.size()) {
        bool matched_scheme = false;
        for (const std::string_view scheme : kSchemes) {
            if (match_ci_at(input, i, scheme)) {
                matched_scheme = true;
                break;
            }
        }
        if (matched_scheme) {
            std::size_t end = i;
            while (end < input.size() && !is_url_token_delim(input[end])) {
                ++end;
            }
            out.append(sanitize_url_for_log(input.substr(i, end - i)));
            i = end;
            continue;
        }
        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string sanitize_telemetry_text(std::string_view raw) {
    if (raw.empty()) {
        return {};
    }
    const std::string urls_clean = sanitize_embedded_urls(raw);
    const std::string log_clean = sanitize_text_for_log(urls_clean);
    return sanitize_utf8_bytes(log_clean);
}

void append_json_escaped(std::string& out, std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    std::size_t i = 0u;
    while (i < s.size()) {
        const char ch = s[i];
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u >= 0x80u) {
            const std::size_t seq_len = utf8_valid_seq_len(s, i);
            if (seq_len > 0u) {
                out.append(s.data() + i, seq_len);
                i += seq_len;
            } else {
                out.push_back('?');
                ++i;
            }
            continue;
        }
        switch (ch) {
        case '"':
            out.append("\\\"");
            break;
        case '\\':
            out.append("\\\\");
            break;
        case '\b':
            out.append("\\b");
            break;
        case '\f':
            out.append("\\f");
            break;
        case '\n':
            out.append("\\n");
            break;
        case '\r':
            out.append("\\r");
            break;
        case '\t':
            out.append("\\t");
            break;
        default:
            if (u < 0x20u || u == 0x7Fu) {
                out.append("\\u00");
                out.push_back(kHex[(u >> 4u) & 0x0Fu]);
                out.push_back(kHex[u & 0x0Fu]);
            } else {
                out.push_back(ch);
            }
            break;
        }
        ++i;
    }
    out.push_back('"');
}

void append_u64(std::string& out, std::uint64_t v) {
    char buf[32]{};
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) {
        out.append(buf, static_cast<std::size_t>(ptr - buf));
    } else {
        out.push_back('0');
    }
}

void append_i64(std::string& out, std::int64_t v) {
    char buf[32]{};
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) {
        out.append(buf, static_cast<std::size_t>(ptr - buf));
    } else {
        out.push_back('0');
    }
}

void append_kv_u64(std::string& out, std::string_view key, std::uint64_t val, bool comma = true) {
    if (comma) {
        out.push_back(',');
    }
    out.push_back('"');
    out.append(key);
    out.append("\":");
    append_u64(out, val);
}

void append_kv_i64(std::string& out, std::string_view key, std::int64_t val, bool comma = true) {
    if (comma) {
        out.push_back(',');
    }
    out.push_back('"');
    out.append(key);
    out.append("\":");
    append_i64(out, val);
}

void append_kv_bool(std::string& out, std::string_view key, bool val, bool comma = true) {
    if (comma) {
        out.push_back(',');
    }
    out.push_back('"');
    out.append(key);
    out.append("\":");
    out.append(val ? "true" : "false");
}

void append_kv_str(std::string& out, std::string_view key, std::string_view val, bool comma = true) {
    if (comma) {
        out.push_back(',');
    }
    out.push_back('"');
    out.append(key);
    out.append("\":");
    append_json_escaped(out, val);
}

const char* log_level_label(std::uint8_t level) noexcept {
    switch (level) {
    case 0u:
        return "DBG";
    case 1u:
        return "INF";
    case 2u:
        return "WRN";
    case 3u:
        return "ERR";
    default:
        return "LOG";
    }
}

void format_log_slot_line(std::string& line, const TelemetryLogSlot& slot) {
    line.clear();
    line.push_back('{');
    append_kv_u64(line, "seq", slot.seq, false);
    append_kv_u64(line, "ts_ms", slot.ts_ms);
    append_kv_str(line, "lvl", log_level_label(slot.level));
    append_kv_str(line, "tag", fixed_str_view(slot.tag, sizeof(slot.tag)));
    append_kv_str(line, "msg", fixed_str_view(slot.msg, sizeof(slot.msg)));
    line.append("}\n");
}

#if defined(__SWITCH__)

struct AlignedFreeDeleter {
    void operator()(std::uint8_t* ptr) const noexcept { std::free(ptr); }
};

using AlignedPageBuffer = std::unique_ptr<std::uint8_t, AlignedFreeDeleter>;

enum class UsbWaitOutcome : std::uint8_t {
    Signaled = 0,
    Stopped = 1,
    TimedOut = 2,
    Error = 3,
};

enum class UsbSendStatus : std::uint8_t {
    Ok = 0,
    Stopped = 1,
    NeedsRecycle = 2,
};

UsbWaitOutcome usb_wait_event_or_stop(Event* io_ev, UEvent* stop_ev, UEvent* resume_ev,
                                      u64 timeout_ns, const std::stop_token& stoken) noexcept {
    if (stoken.stop_requested() || !stop_ev) {
        return UsbWaitOutcome::Stopped;
    }
    if (!io_ev) {
        return UsbWaitOutcome::Error;
    }
    const Waiter waiters[3] = {
        waiterForEvent(io_ev),
        waiterForUEvent(stop_ev),
        resume_ev ? waiterForUEvent(resume_ev) : waiterForUEvent(stop_ev),
    };
    const s32 count = resume_ev ? 3 : 2;
    s32 idx = -1;
    const Result rc = waitObjects(&idx, waiters, count, timeout_ns);
    if (R_SUCCEEDED(rc)) {
        if (idx == 1 || stoken.stop_requested()) {
            return UsbWaitOutcome::Stopped;
        }
        if (idx == 2) {
            return UsbWaitOutcome::TimedOut;
        }
        return (idx == 0) ? UsbWaitOutcome::Signaled : UsbWaitOutcome::Error;
    }
    if (stoken.stop_requested()) {
        return UsbWaitOutcome::Stopped;
    }
    return (rc == KERNELRESULT(TimedOut)) ? UsbWaitOutcome::TimedOut : UsbWaitOutcome::Error;
}

bool usb_sleep_interruptible(UEvent* stop_ev, UEvent* resume_ev, u64 duration_ns,
                             const std::stop_token& stoken,
                             const std::atomic<std::uint64_t>* resume_gen = nullptr,
                             std::uint64_t observed_resume_gen = 0u) noexcept {
    u64 remaining = duration_ns;
    while (remaining > 0ULL) {
        if (stoken.stop_requested() || !stop_ev) {
            return false;
        }
        if (resume_gen && resume_gen->load(std::memory_order_acquire) != observed_resume_gen) {
            return true;
        }
        const u64 step = UsbTelemetry::next_sleep_slice_ns(remaining);
        if (resume_ev) {
            const Waiter waiters[2] = {
                waiterForUEvent(stop_ev),
                waiterForUEvent(resume_ev),
            };
            s32 idx = -1;
            const Result rc = waitObjects(&idx, waiters, 2, step);
            if (R_SUCCEEDED(rc)) {
                if (idx == 0 || stoken.stop_requested()) {
                    return false;
                }
                // Woken by resume_ev -> return promptly so loop observes resume_gen and recycles.
                return true;
            }
            if (stoken.stop_requested()) {
                return false;
            }
        } else {
            const Result rc = waitSingle(waiterForUEvent(stop_ev), step);
            if (R_SUCCEEDED(rc) || stoken.stop_requested()) {
                return false;
            }
        }
        remaining -= step;
    }
    return !stoken.stop_requested();
}

bool switch_usb_comms_open(Event*& out_read_ev, Event*& out_write_ev,
                           std::atomic<bool>& usb_comms_initialized) noexcept {
    out_read_ev = nullptr;
    out_write_ev = nullptr;
    const UsbCommsInterfaceInfo info{
        .bInterfaceClass = 0xFFu,
        .bInterfaceSubClass = 0xFFu,
        .bInterfaceProtocol = 0x00u,
    };
    const Result rc = usbCommsInitializeEx(1u, &info, 0x057Eu, 0x2000u);
    if (R_FAILED(rc)) {
        usb_comms_initialized.store(false, std::memory_order_release);
        return false;
    }
    usbCommsSetErrorHandling(false);
    Event* r_ev = usbCommsGetReadCompletionEvent(0u);
    Event* w_ev = usbCommsGetWriteCompletionEvent(0u);
    if (!r_ev || !w_ev) {
        usbCommsExit();
        usb_comms_initialized.store(false, std::memory_order_release);
        return false;
    }
    out_read_ev = r_ev;
    out_write_ev = w_ev;
    usb_comms_initialized.store(true, std::memory_order_release);
    return true;
}

[[gnu::noinline]] bool recycle_usb_comms(Event*& read_ev, Event*& write_ev, UEvent* stop_ev,
                                         UEvent* resume_ev,
                                         std::atomic<bool>& usb_comms_initialized,
                                         const std::stop_token& stoken) noexcept {
    UsbTelemetry::instance().set_usb_ready(false);
    read_ev = nullptr;
    write_ev = nullptr;
    if (usb_comms_initialized.exchange(false, std::memory_order_acq_rel)) {
        usbCommsExit();
    }
    constexpr u64 kRecycleBackoffNs = 280'000'000ULL;
    if (!usb_sleep_interruptible(stop_ev, resume_ev, kRecycleBackoffNs, stoken) ||
        stoken.stop_requested()) {
        return false;
    }
    return switch_usb_comms_open(read_ev, write_ev, usb_comms_initialized);
}

[[gnu::noinline]] UsbSendStatus usb_send_chunk(
    Event* write_ev, UEvent* stop_ev, UEvent* resume_ev, std::uint8_t* tx_buf,
    std::span<const std::uint8_t> data, const std::atomic<std::uint64_t>* resume_gen,
    std::uint64_t observed_resume_gen, const std::stop_token& stoken) noexcept {
    if (stoken.stop_requested()) {
        return UsbSendStatus::Stopped;
    }
    if (!write_ev || !stop_ev || !tx_buf || data.empty() || data.size() > 4096u) {
        return UsbSendStatus::NeedsRecycle;
    }
    std::memcpy(tx_buf, data.data(), data.size());
    u32 urb_id = 0u;
    if (R_FAILED(usbCommsWriteAsync(tx_buf, data.size(), &urb_id, 0u))) {
        return UsbSendStatus::NeedsRecycle;
    }
    constexpr u64 kPollNs = UsbTelemetry::kPollNs;
    constexpr u64 kWriteDeadlineNs = 2'500'000'000ULL;
    const u64 start_tick = armGetSystemTick();

    while (!stoken.stop_requested()) {
        if (resume_gen && resume_gen->load(std::memory_order_acquire) != observed_resume_gen) {
            return UsbSendStatus::NeedsRecycle;
        }
        const u64 elapsed_ns = armTicksToNs(armGetSystemTick() - start_tick);
        if (elapsed_ns >= kWriteDeadlineNs) {
            return UsbSendStatus::NeedsRecycle;
        }
        const u64 wait_ns = std::min<u64>(kPollNs, kWriteDeadlineNs - elapsed_ns);
        const UsbWaitOutcome w =
            usb_wait_event_or_stop(write_ev, stop_ev, resume_ev, wait_ns, stoken);
        if (w == UsbWaitOutcome::Signaled) {
            u32 written = 0u;
            const Result rrc = usbCommsGetWriteResult(urb_id, &written, 0u);
            return (R_SUCCEEDED(rrc) && written == data.size()) ? UsbSendStatus::Ok
                                                                : UsbSendStatus::NeedsRecycle;
        }
        if (w == UsbWaitOutcome::Stopped) {
            return UsbSendStatus::Stopped;
        }
        if (w == UsbWaitOutcome::Error) {
            return UsbSendStatus::NeedsRecycle;
        }
    }
    return UsbSendStatus::Stopped;
}

[[gnu::noinline]] UsbSendStatus usb_send_reply(
    Event* write_ev, UEvent* stop_ev, UEvent* resume_ev, std::uint8_t* tx_buf,
    std::uint32_t cmd_echo, std::string_view payload,
    const std::atomic<std::uint64_t>* resume_gen, std::uint64_t observed_resume_gen,
    const std::stop_token& stoken) noexcept {
    constexpr std::size_t kChunkBytes = 4096u;
    std::array<std::uint8_t, UsbTelemetry::kReplyHeaderBytes> hdr{};
    encode_reply_header(hdr, cmd_echo, static_cast<std::uint32_t>(payload.size()));

    UsbSendStatus st = usb_send_chunk(write_ev, stop_ev, resume_ev, tx_buf, hdr, resume_gen,
                                      observed_resume_gen, stoken);
    if (st != UsbSendStatus::Ok) {
        return st;
    }
    std::size_t sent = 0u;
    while (sent < payload.size()) {
        if (stoken.stop_requested()) {
            return UsbSendStatus::Stopped;
        }
        const std::size_t n = std::min<std::size_t>(kChunkBytes, payload.size() - sent);
        const auto* ptr = reinterpret_cast<const std::uint8_t*>(payload.data() + sent);
        st = usb_send_chunk(write_ev, stop_ev, resume_ev, tx_buf,
                            std::span<const std::uint8_t>(ptr, n), resume_gen, observed_resume_gen,
                            stoken);
        if (st != UsbSendStatus::Ok) {
            return st;
        }
        sent += n;
    }
    return UsbSendStatus::Ok;
}

void configure_switch_background_thread(std::size_t slot_hint) noexcept {
    // Keep Core 0 dedicated to 60 FPS Deko3D/JS and Core 2 dedicated to real-time AudrenMixer.
    // Strictly pin the requested background slot (slot_hint=0 -> Core 1 only) so Horizon OS
    // never migrates USB telemetry onto Core 2.
    u64 core_mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&core_mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) &&
        core_mask != 0) {
        const s32 preferred_core = UsbTelemetry::preferred_worker_core(slot_hint);
        const u64 single_core_mask = core_mask & (1ULL << static_cast<u64>(preferred_core));
        if (single_core_mask != 0ULL) {
            (void)svcSetThreadCoreMask(CUR_THREAD_HANDLE, preferred_core,
                                       static_cast<u32>(single_core_mask));
        }
    }
}

[[gnu::noinline]] void switch_usb_telemetry_loop(
    std::stop_token stoken, std::uint8_t* rx_buf, std::uint8_t* tx_buf, UEvent* stop_ev,
    UEvent* resume_ev, const std::atomic<std::uint64_t>* resume_gen,
    std::atomic<bool>* usb_comms_initialized) noexcept {
    // Pin USB telemetry strictly to Core 1 (slot_hint=0 -> Core 1; Core 0 = Deko3D/JS,
    // Core 2 = AudrenMixer 48-voice real-time audio feeder).
    configure_switch_background_thread(0u);
    auto& telemetry = UsbTelemetry::instance();
    if (!rx_buf || !tx_buf || !stop_ev || !usb_comms_initialized) {
        telemetry.set_usb_ready(false);
        return;
    }

    constexpr u64 kPollNs = UsbTelemetry::kPollNs;
    constexpr u64 kDisconnectedMinBackoffNs = UsbTelemetry::kDisconnectedMinBackoffNs;
    constexpr std::size_t kChunkBytes = 4096u;

    Event* read_ev = usbCommsGetReadCompletionEvent(0u);
    Event* write_ev = usbCommsGetWriteCompletionEvent(0u);
    std::uint64_t observed_resume_gen =
        resume_gen ? resume_gen->load(std::memory_order_acquire) : 0u;
    std::uint32_t consecutive_io_errors = 0u;
    u64 error_backoff_ns = kDisconnectedMinBackoffNs;
    u64 last_recycle_tick = armGetSystemTick();
    bool had_active_rx = false;

    auto advance_error_backoff = [&]() noexcept {
        (void)usb_sleep_interruptible(stop_ev, resume_ev, error_backoff_ns, stoken, resume_gen,
                                      observed_resume_gen);
        error_backoff_ns = UsbTelemetry::next_unattached_backoff_ns(error_backoff_ns);
    };

    auto do_recycle = [&]() noexcept {
        consecutive_io_errors = 0u;
        had_active_rx = false;
        if (resume_gen) {
            observed_resume_gen = resume_gen->load(std::memory_order_acquire);
        }
        last_recycle_tick = armGetSystemTick();
        if (!recycle_usb_comms(read_ev, write_ev, stop_ev, resume_ev, *usb_comms_initialized,
                               stoken)) {
            advance_error_backoff();
        }
    };

    while (!stoken.stop_requested()) {
        const std::uint64_t cur_resume_gen =
            resume_gen ? resume_gen->load(std::memory_order_acquire) : 0u;
        if (cur_resume_gen != observed_resume_gen) {
            observed_resume_gen = cur_resume_gen;
            error_backoff_ns = kDisconnectedMinBackoffNs;
            do_recycle();
            continue;
        }
        if (!usb_comms_initialized->load(std::memory_order_acquire) || !read_ev || !write_ev) {
            do_recycle();
            continue;
        }

        u32 rx_urb_id = 0u;
        const Result post_rc = usbCommsReadAsync(rx_buf, kChunkBytes, &rx_urb_id, 0u);
        if (R_FAILED(post_rc)) {
            telemetry.set_usb_ready(false);
            ++consecutive_io_errors;
            const u64 since_recycle_ns = armTicksToNs(armGetSystemTick() - last_recycle_tick);
            if (UsbTelemetry::should_recycle_on_io_error(consecutive_io_errors, had_active_rx,
                                                         since_recycle_ns)) {
                do_recycle();
            } else {
                advance_error_backoff();
            }
            continue;
        }

        telemetry.set_usb_ready(true);

        bool read_completed = false;
        bool need_recycle = false;
        while (!stoken.stop_requested()) {
            const std::uint64_t poll_resume_gen =
                resume_gen ? resume_gen->load(std::memory_order_acquire) : 0u;
            if (poll_resume_gen != observed_resume_gen) {
                observed_resume_gen = poll_resume_gen;
                error_backoff_ns = kDisconnectedMinBackoffNs;
                need_recycle = true;
                break;
            }
            const UsbWaitOutcome w =
                usb_wait_event_or_stop(read_ev, stop_ev, resume_ev, kPollNs, stoken);
            if (w == UsbWaitOutcome::Signaled) {
                read_completed = true;
                break;
            }
            if (w == UsbWaitOutcome::Stopped) {
                break;
            }
            if (w == UsbWaitOutcome::Error) {
                need_recycle = true;
                break;
            }
        }
        if (stoken.stop_requested()) {
            break;
        }
        if (need_recycle) {
            do_recycle();
            continue;
        }
        if (!read_completed) {
            continue;
        }

        u32 rx_bytes = 0u;
        const Result res_rc = usbCommsGetReadResult(rx_urb_id, &rx_bytes, 0u);
        if (R_FAILED(res_rc) || rx_bytes == 0u) {
            telemetry.set_usb_ready(false);
            ++consecutive_io_errors;
            const u64 since_recycle_ns = armTicksToNs(armGetSystemTick() - last_recycle_tick);
            if (UsbTelemetry::should_recycle_on_io_error(consecutive_io_errors, had_active_rx,
                                                         since_recycle_ns)) {
                do_recycle();
            } else {
                advance_error_backoff();
            }
            continue;
        }

        consecutive_io_errors = 0u;
        error_backoff_ns = kDisconnectedMinBackoffNs;
        had_active_rx = true;
        const std::size_t rx_len = std::min<std::size_t>(rx_bytes, kChunkBytes);
        telemetry.note_usb_rx_cmd();

        std::uint32_t cmd_echo = 0u;
        std::uint64_t pending_drain_cursor = 0u;
        std::string payload;
        try {
            payload = telemetry.dispatch_read_only_command(
                std::span<const std::uint8_t>(rx_buf, rx_len), cmd_echo, &pending_drain_cursor);
        } catch (...) {
            payload = "ERR internal\n";
            pending_drain_cursor = 0u;
        }
        if (payload.size() > UsbTelemetry::kMaxPayloadBytes) {
            payload.resize(UsbTelemetry::kMaxPayloadBytes);
        }

        const UsbSendStatus tx_status =
            usb_send_reply(write_ev, stop_ev, resume_ev, tx_buf, cmd_echo, payload, resume_gen,
                           observed_resume_gen, stoken);
        if (tx_status == UsbSendStatus::Ok) {
            if (pending_drain_cursor > 0u) {
                telemetry.commit_drain_cursor(pending_drain_cursor);
            }
        } else if (tx_status == UsbSendStatus::Stopped) {
            break;
        } else {
            telemetry.note_usb_tx_error();
            do_recycle();
        }
    }

    telemetry.set_usb_ready(false);
}

#endif // defined(__SWITCH__)

} // namespace

struct UsbTelemetry::SwitchWorker {
#if defined(__SWITCH__)
    AlignedPageBuffer dma_buf;
    UEvent stop_ev{};
    UEvent resume_ev{};
    std::atomic<bool> usb_comms_initialized{false};
    std::jthread thread;
#else
    int dummy = 0;
#endif
};

const char* telemetry_error_domain_name(TelemetryErrorDomain domain) noexcept {
    switch (domain) {
    case TelemetryErrorDomain::Engine:
        return "engine";
    case TelemetryErrorDomain::Audio:
        return "audio";
    case TelemetryErrorDomain::Gpu:
        return "gpu";
    case TelemetryErrorDomain::Font:
        return "font";
    case TelemetryErrorDomain::Save:
        return "save";
    case TelemetryErrorDomain::Pool:
        return "pool";
    case TelemetryErrorDomain::App:
        return "app";
    }
    return "app";
}

void TelemetrySnapshot::set_active_scene(std::string_view v) noexcept {
    copy_utf8_fixed(std::span<char>(active_scene), v);
}

void TelemetrySnapshot::set_active_game_id(std::string_view v) noexcept {
    copy_utf8_fixed(std::span<char>(active_game_id), v);
}

std::expected<UsbTelemetryCmd, UsbTelemetryParseError>
parse_usb_command(std::span<const std::uint8_t> rx) noexcept {
    if (rx.size() < UsbTelemetry::kCmdFrameBytes) {
        return std::unexpected(UsbTelemetryParseError::TooShort);
    }
    if (rx[0] != static_cast<std::uint8_t>('O') || rx[1] != static_cast<std::uint8_t>('N') ||
        rx[2] != static_cast<std::uint8_t>('X')) {
        return std::unexpected(UsbTelemetryParseError::BadMagic);
    }
    switch (static_cast<char>(rx[3])) {
    case 'P':
        return UsbTelemetryCmd::Ping;
    case 'S':
        return UsbTelemetryCmd::Snapshot;
    case 'L':
        return UsbTelemetryCmd::Logs;
    case 'D':
        return UsbTelemetryCmd::DrainLogs;
    case 'E':
        return UsbTelemetryCmd::Errors;
    default:
        return std::unexpected(UsbTelemetryParseError::UnknownOpcode);
    }
}

void encode_reply_header(std::span<std::uint8_t, 12> dst, std::uint32_t cmd_echo,
                         std::uint32_t payload_len) noexcept {
    dst[0] = static_cast<std::uint8_t>('O');
    dst[1] = static_cast<std::uint8_t>('N');
    dst[2] = static_cast<std::uint8_t>('X');
    dst[3] = static_cast<std::uint8_t>('R');
    endian::write_le32(dst.data() + 4u, cmd_echo);
    endian::write_le32(dst.data() + 8u, payload_len);
}

UsbTelemetry::UsbTelemetry() noexcept : start_tp_(std::chrono::steady_clock::now()) {}

UsbTelemetry::~UsbTelemetry() {
    (void)set_usb_service_enabled(false, false);
}

UsbTelemetry& UsbTelemetry::instance() noexcept {
    static UsbTelemetry inst;
    return inst;
}

void UsbTelemetry::log_sink(int level, const char* tag, const char* msg) noexcept {
    instance().record_log(level, tag ? std::string_view(tag) : std::string_view{},
                          msg ? std::string_view(msg) : std::string_view{});
}

void UsbTelemetry::set_enabled(bool enabled) noexcept {
    enabled_.store(enabled, std::memory_order_release);
}

bool UsbTelemetry::set_usb_service_enabled(bool enabled, bool full_ram_mode) noexcept {
#if defined(__SWITCH__)
    if (!enabled) {
        std::unique_ptr<SwitchWorker> old_worker;
        try {
            std::lock_guard<std::mutex> lock(worker_mutex_);
            old_worker = std::move(switch_worker_);
        } catch (...) {
            old_worker = std::move(switch_worker_);
        }
        if (old_worker) {
            if (old_worker->thread.joinable()) {
                old_worker->thread.request_stop();
                ueventSignal(&old_worker->stop_ev);
                old_worker->thread.join();
            }
            if (old_worker->usb_comms_initialized.exchange(false, std::memory_order_acq_rel)) {
                usbCommsExit();
            }
            old_worker.reset();
        }
        set_log_sink(nullptr);
        set_usb_ready(false);
        set_enabled(false);
        return true;
    }

    if (!full_ram_mode) {
        return false;
    }
    try {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (switch_worker_ && switch_worker_->thread.joinable()) {
            return true;
        }
    } catch (...) {
        return false;
    }

    auto worker = std::make_unique<SwitchWorker>();
    AlignedPageBuffer dma(static_cast<std::uint8_t*>(::aligned_alloc(4096u, 8192u)));
    if (!dma) {
        return false;
    }
    std::memset(dma.get(), 0, 8192u);
    Event* read_ev = nullptr;
    Event* write_ev = nullptr;
    if (!switch_usb_comms_open(read_ev, write_ev, worker->usb_comms_initialized)) {
        return false;
    }

    worker->dma_buf = std::move(dma);
    ueventCreate(&worker->stop_ev, false);
    ueventCreate(&worker->resume_ev, true);
    reset_usb_session_counters();
    set_enabled(true);
    set_usb_ready(false);
    set_log_sink(&UsbTelemetry::log_sink);

    std::uint8_t* rx_buf = worker->dma_buf.get();
    std::uint8_t* tx_buf = rx_buf + 4096u;
    UEvent* stop_ev = &worker->stop_ev;
    UEvent* resume_ev = &worker->resume_ev;
    const std::atomic<std::uint64_t>* resume_gen = &resume_gen_;
    std::atomic<bool>* comms_ok = &worker->usb_comms_initialized;
    try {
        worker->thread = std::jthread([rx_buf, tx_buf, stop_ev, resume_ev, resume_gen,
                                       comms_ok](std::stop_token stoken) {
            switch_usb_telemetry_loop(stoken, rx_buf, tx_buf, stop_ev, resume_ev, resume_gen,
                                      comms_ok);
        });
    } catch (...) {
        set_log_sink(nullptr);
        set_usb_ready(false);
        set_enabled(false);
        if (worker->usb_comms_initialized.exchange(false, std::memory_order_acq_rel)) {
            usbCommsExit();
        }
        return false;
    }
    try {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        switch_worker_ = std::move(worker);
    } catch (...) {
        worker->thread.request_stop();
        ueventSignal(&worker->stop_ev);
        worker->thread.join();
        set_log_sink(nullptr);
        set_usb_ready(false);
        set_enabled(false);
        if (worker->usb_comms_initialized.exchange(false, std::memory_order_acq_rel)) {
            usbCommsExit();
        }
        return false;
    }
    log_info("USB", "Read-only USB telemetry enabled (ONX1 057e:2000)");
    return true;
#else
    if (!enabled) {
        set_log_sink(nullptr);
        set_usb_ready(false);
        set_enabled(false);
        return true;
    }
    if (!full_ram_mode) {
        return false;
    }
    reset_usb_session_counters();
    set_enabled(true);
    set_usb_ready(false);
    set_log_sink(&UsbTelemetry::log_sink);
    return true;
#endif
}

void UsbTelemetry::notify_platform_resume() noexcept {
    resume_gen_.fetch_add(1u, std::memory_order_acq_rel);
#if defined(__SWITCH__)
    try {
        std::lock_guard<std::mutex> lock(worker_mutex_);
        if (switch_worker_) {
            ueventSignal(&switch_worker_->resume_ev);
        }
    } catch (...) {
    }
#endif
}

void UsbTelemetry::set_usb_ready(bool ready) noexcept {
    usb_ready_.store(ready, std::memory_order_release);
}

void UsbTelemetry::note_usb_rx_cmd() noexcept {
    usb_rx_cmds_.fetch_add(1u, std::memory_order_relaxed);
}

void UsbTelemetry::note_usb_tx_error() noexcept {
    usb_tx_errors_.fetch_add(1u, std::memory_order_relaxed);
}

void UsbTelemetry::reset_usb_session_counters() noexcept {
    usb_rx_cmds_.store(0u, std::memory_order_release);
    usb_tx_errors_.store(0u, std::memory_order_release);
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.usb_rx_cmds = 0u;
    snapshot_.usb_tx_errors = 0u;
}

std::uint64_t UsbTelemetry::elapsed_ms_now() const noexcept {
    const auto now = std::chrono::steady_clock::now();
    const auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_tp_);
    return (delta.count() > 0) ? static_cast<std::uint64_t>(delta.count()) : 0u;
}

void UsbTelemetry::record_log(int level, std::string_view tag, std::string_view msg) noexcept {
    if (!enabled_.load(std::memory_order_acquire)) {
        return;
    }
    try {
        const std::string safe_tag = sanitize_telemetry_text(tag.empty() ? "APP" : tag);
        const std::string safe_msg = sanitize_telemetry_text(msg);
        const std::uint64_t now_ms = elapsed_ms_now();
        const std::uint32_t ts_ms = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(now_ms, std::numeric_limits<std::uint32_t>::max()));
        const std::uint8_t clamped_lvl = static_cast<std::uint8_t>(std::clamp(level, 0, 3));

        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_.load(std::memory_order_relaxed)) {
            return;
        }
        LogSlot& slot = logs_[log_head_];
        slot.seq = next_log_seq_++;
        slot.ts_ms = ts_ms;
        slot.level = clamped_lvl;
        copy_utf8_fixed(std::span<char>(slot.tag), safe_tag);
        copy_utf8_fixed(std::span<char>(slot.msg), safe_msg);

        log_head_ = (log_head_ + 1u) % kLogCapacity;
        if (log_count_ < kLogCapacity) {
            ++log_count_;
        }
    } catch (...) {
    }
}

void UsbTelemetry::record_error(TelemetryErrorDomain domain, std::int64_t code,
                                std::string_view subject, std::string_view detail,
                                std::int32_t subcode, std::uint16_t fail_count,
                                std::uint16_t flags) noexcept {
    if (!enabled_.load(std::memory_order_acquire)) {
        return;
    }
    try {
        const std::string safe_subject = sanitize_telemetry_text(subject);
        const std::string safe_detail = sanitize_telemetry_text(detail);
        const std::uint64_t now_ms = elapsed_ms_now();
        const std::uint32_t ts_ms = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(now_ms, std::numeric_limits<std::uint32_t>::max()));

        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_.load(std::memory_order_relaxed)) {
            return;
        }
        ErrorEvent& ev = errors_[error_head_];
        ev.seq = next_error_seq_++;
        ev.code = code;
        ev.ts_ms = ts_ms;
        ev.subcode = subcode;
        ev.fail_count = fail_count;
        ev.flags = flags;
        ev.domain = domain;
        copy_utf8_fixed(std::span<char>(ev.subject), safe_subject);
        copy_utf8_fixed(std::span<char>(ev.detail), safe_detail);

        error_head_ = (error_head_ + 1u) % kErrorCapacity;
        if (error_count_ < kErrorCapacity) {
            ++error_count_;
        }
    } catch (...) {
    }
}

void UsbTelemetry::update_snapshot(const TelemetrySnapshot& snapshot) noexcept {
    if (!enabled_.load(std::memory_order_acquire)) {
        return;
    }
    try {
        TelemetrySnapshot sanitized = snapshot;
        const std::string safe_scene = sanitize_telemetry_text(
            fixed_str_view(snapshot.active_scene, sizeof(snapshot.active_scene)));
        const std::string safe_game = sanitize_telemetry_text(
            fixed_str_view(snapshot.active_game_id, sizeof(snapshot.active_game_id)));
        sanitized.set_active_scene(safe_scene);
        sanitized.set_active_game_id(safe_game);

        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_.load(std::memory_order_relaxed)) {
            return;
        }
        snapshot_ = sanitized;
    } catch (...) {
    }
}

std::string UsbTelemetry::format_logs_jsonl(bool drain_incremental) {
    return format_logs_jsonl_impl(drain_incremental, nullptr);
}

std::string UsbTelemetry::format_logs_jsonl_impl(bool drain_incremental,
                                                 std::uint64_t* out_pending_drain_cursor) {
    if (out_pending_drain_cursor != nullptr) {
        *out_pending_drain_cursor = 0u;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::string out;
    if (log_count_ == 0u) {
        return out;
    }

    const std::size_t start = (log_head_ + kLogCapacity - log_count_) % kLogCapacity;
    std::string line;
    line.reserve(320u);

    if (!drain_incremental) {
        std::size_t total_bytes = 0u;
        std::size_t first_idx = log_count_;
        for (std::size_t rev = log_count_; rev > 0u; --rev) {
            const std::size_t idx = rev - 1u;
            const LogSlot& slot = logs_[(start + idx) % kLogCapacity];
            if (slot.seq == 0u) {
                continue;
            }
            format_log_slot_line(line, slot);
            if (total_bytes + line.size() > kMaxPayloadBytes) {
                break;
            }
            total_bytes += line.size();
            first_idx = idx;
        }
        if (first_idx >= log_count_) {
            return out;
        }
        out.reserve(total_bytes);
        for (std::size_t i = first_idx; i < log_count_; ++i) {
            const LogSlot& slot = logs_[(start + i) % kLogCapacity];
            if (slot.seq == 0u) {
                continue;
            }
            format_log_slot_line(line, slot);
            if (out.size() + line.size() > kMaxPayloadBytes) {
                break;
            }
            out.append(line);
        }
        return out;
    }

    out.reserve(std::min<std::size_t>(log_count_ * 160u, kMaxPayloadBytes));
    std::uint64_t last_emitted_seq = 0u;

    for (std::size_t i = 0u; i < log_count_; ++i) {
        const LogSlot& slot = logs_[(start + i) % kLogCapacity];
        if (slot.seq == 0u || slot.seq <= drain_cursor_seq_) {
            continue;
        }
        format_log_slot_line(line, slot);
        if (out.size() + line.size() > kMaxPayloadBytes) {
            break;
        }
        out.append(line);
        last_emitted_seq = slot.seq;
    }

    if (out_pending_drain_cursor != nullptr) {
        *out_pending_drain_cursor = last_emitted_seq;
    } else if (last_emitted_seq > drain_cursor_seq_) {
        drain_cursor_seq_ = last_emitted_seq;
    }
    return out;
}

void UsbTelemetry::commit_drain_cursor(std::uint64_t seq) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (seq > drain_cursor_seq_) {
        drain_cursor_seq_ = seq;
    }
}

std::string UsbTelemetry::format_errors_json() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string out;
    out.reserve(std::min<std::size_t>(error_count_ * 224u + 4u, kMaxPayloadBytes));
    out.push_back('[');

    const std::size_t start = (error_head_ + kErrorCapacity - error_count_) % kErrorCapacity;
    bool first = true;
    std::string item;
    item.reserve(320u);

    for (std::size_t i = 0u; i < error_count_; ++i) {
        const ErrorEvent& ev = errors_[(start + i) % kErrorCapacity];
        if (ev.seq == 0u) {
            continue;
        }
        item.clear();
        if (!first) {
            item.push_back(',');
        }
        item.push_back('{');
        append_kv_u64(item, "seq", ev.seq, false);
        append_kv_u64(item, "ts_ms", ev.ts_ms);
        append_kv_str(item, "domain", telemetry_error_domain_name(ev.domain));
        append_kv_i64(item, "code", ev.code);
        append_kv_i64(item, "subcode", ev.subcode);
        append_kv_u64(item, "fail_count", ev.fail_count);
        append_kv_u64(item, "flags", ev.flags);
        append_kv_str(item, "subject", fixed_str_view(ev.subject, sizeof(ev.subject)));
        append_kv_str(item, "detail", fixed_str_view(ev.detail, sizeof(ev.detail)));
        item.push_back('}');

        if (out.size() + item.size() + 2u > kMaxPayloadBytes) {
            break;
        }
        out.append(item);
        first = false;
    }

    out.append("]\n");
    return out;
}

std::string UsbTelemetry::format_snapshot_json() const {
    TelemetrySnapshot snap{};
    std::uint64_t log_seq = 0u;
    std::uint64_t error_seq = 0u;
    std::size_t log_buffered = 0u;
    std::size_t error_buffered = 0u;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snap = snapshot_;
        log_seq = (next_log_seq_ > 1u) ? (next_log_seq_ - 1u) : 0u;
        error_seq = (next_error_seq_ > 1u) ? (next_error_seq_ - 1u) : 0u;
        log_buffered = log_count_;
        error_buffered = error_count_;
    }

    const bool enabled = enabled_.load(std::memory_order_acquire);
    const bool usb_ready = usb_ready_.load(std::memory_order_acquire);
    const std::uint64_t rx_cmds =
        std::max(snap.usb_rx_cmds, usb_rx_cmds_.load(std::memory_order_acquire));
    const std::uint64_t tx_errs =
        std::max(snap.usb_tx_errors, usb_tx_errors_.load(std::memory_order_acquire));
    const std::uint64_t uptime_ms = (snap.uptime_ms != 0u) ? snap.uptime_ms : elapsed_ms_now();

    std::string out;
    out.reserve(640u);
    out.push_back('{');
    append_kv_str(out, "proto", "ONX1", false);
    append_kv_bool(out, "enabled", enabled);
    append_kv_u64(out, "uptime_ms", uptime_ms);
    append_kv_u64(out, "fps_x10", snap.fps_x10);
    append_kv_u64(out, "frame_ms_avg_x10", snap.frame_ms_avg_x10);
    append_kv_u64(out, "frame_ms_max_x10", snap.frame_ms_max_x10);
    append_kv_u64(out, "gpu_live_textures", snap.gpu_live_textures);
    append_kv_u64(out, "gpu_vram_used_bytes", snap.gpu_vram_used_bytes);
    append_kv_u64(out, "audio_active_voices", snap.audio_active_voices);
    append_kv_u64(out, "script_line", snap.script_line);
    append_kv_u64(out, "memory_mode", snap.memory_mode);
    append_kv_u64(out, "scene_depth", snap.scene_depth);
    append_kv_str(out, "active_scene",
                  fixed_str_view(snap.active_scene, sizeof(snap.active_scene)));
    append_kv_str(out, "active_game_id",
                  fixed_str_view(snap.active_game_id, sizeof(snap.active_game_id)));
    append_kv_bool(out, "usb_ready", usb_ready);
    append_kv_u64(out, "usb_rx_cmds", rx_cmds);
    append_kv_u64(out, "usb_tx_errors", tx_errs);
    append_kv_u64(out, "log_seq", log_seq);
    append_kv_u64(out, "log_buffered", log_buffered);
    append_kv_u64(out, "error_seq", error_seq);
    append_kv_u64(out, "error_buffered", error_buffered);
    out.append("}\n");
    return out;
}

std::string UsbTelemetry::dispatch_read_only_command(std::span<const std::uint8_t> rx,
                                                     std::uint32_t& out_cmd_echo) {
    return dispatch_read_only_command(rx, out_cmd_echo, nullptr);
}

std::string UsbTelemetry::dispatch_read_only_command(std::span<const std::uint8_t> rx,
                                                     std::uint32_t& out_cmd_echo,
                                                     std::uint64_t* out_pending_drain_cursor) {
    if (out_pending_drain_cursor != nullptr) {
        *out_pending_drain_cursor = 0u;
    }
    out_cmd_echo = (rx.size() >= kCmdFrameBytes) ? static_cast<std::uint32_t>(rx[3]) : 0u;
    const auto parsed = parse_usb_command(rx);
    if (!parsed) {
        if (parsed.error() == UsbTelemetryParseError::UnknownOpcode) {
            return "ERR read_only_unknown_cmd\n";
        }
        return "ERR read_only_bad_frame\n";
    }
    switch (*parsed) {
    case UsbTelemetryCmd::Ping:
        return "PONG ONX1\n";
    case UsbTelemetryCmd::Snapshot:
        return format_snapshot_json();
    case UsbTelemetryCmd::Logs:
        return format_logs_jsonl_impl(false, nullptr);
    case UsbTelemetryCmd::DrainLogs:
        return format_logs_jsonl_impl(true, out_pending_drain_cursor);
    case UsbTelemetryCmd::Errors:
        return format_errors_json();
    }
    return "ERR read_only_unknown_cmd\n";
}

void UsbTelemetry::reset_for_test() noexcept {
    enabled_.store(false, std::memory_order_release);
    usb_ready_.store(false, std::memory_order_release);
    usb_rx_cmds_.store(0u, std::memory_order_release);
    usb_tx_errors_.store(0u, std::memory_order_release);
    resume_gen_.store(0u, std::memory_order_release);

    std::lock_guard<std::mutex> lock(mutex_);
    start_tp_ = std::chrono::steady_clock::now();
    logs_.fill(LogSlot{});
    next_log_seq_ = 1u;
    log_head_ = 0u;
    log_count_ = 0u;
    drain_cursor_seq_ = 0u;

    errors_.fill(ErrorEvent{});
    next_error_seq_ = 1u;
    error_head_ = 0u;
    error_count_ = 0u;

    snapshot_ = TelemetrySnapshot{};
}

} // namespace winter
