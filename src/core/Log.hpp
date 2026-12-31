#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace winter {

// Keep credentials, host home paths, and query secrets out of ordinary log lines.
[[nodiscard]] std::string sanitize_url_for_log(std::string_view url);
[[nodiscard]] std::string sanitize_text_for_log(std::string_view text);

enum class LogLevel : int {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

struct RingLogEntry {
    std::uint64_t seq = 0u;
    LogLevel level = LogLevel::Info;
    std::string tag;
    std::string msg;
};

using LogSinkFn = void (*)(int level, const char* tag, const char* msg);

/** Installs a platform log sink (e.g. UsbTelemetry::log_sink); pass nullptr to detach. */
void set_log_sink(LogSinkFn fn) noexcept;

/** Sets the minimum log level emitted (default: LogLevel::Debug). */
void set_min_log_level(LogLevel lvl) noexcept;

/** Returns the current minimum log level. */
[[nodiscard]] LogLevel get_min_log_level() noexcept;

/** Returns up to `max_entries` most recent sanitized in-memory ring entries (oldest first). */
[[nodiscard]] std::vector<RingLogEntry> get_recent_ring_logs(std::size_t max_entries = 256u);

/** Clears the in-memory sanitized log ring (primarily for deterministic unit tests). */
void clear_ring_logs() noexcept;

void log_vmsg(LogLevel lvl, const char* tag, const char* fmt, std::va_list args);

#if defined(__GNUC__) || defined(__clang__)
#define WINTER_PRINTF_ATTR(fmt_idx, args_idx) __attribute__((format(printf, fmt_idx, args_idx)))
#else
#define WINTER_PRINTF_ATTR(fmt_idx, args_idx)
#endif

WINTER_PRINTF_ATTR(3, 4)
void log_msg(LogLevel lvl, const char* tag, const char* fmt, ...);

WINTER_PRINTF_ATTR(2, 3)
inline void log_debug(const char* tag, const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    log_vmsg(LogLevel::Debug, tag, fmt, args);
    va_end(args);
}

WINTER_PRINTF_ATTR(2, 3)
inline void log_info(const char* tag, const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    log_vmsg(LogLevel::Info, tag, fmt, args);
    va_end(args);
}

WINTER_PRINTF_ATTR(2, 3)
inline void log_warn(const char* tag, const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    log_vmsg(LogLevel::Warn, tag, fmt, args);
    va_end(args);
}

WINTER_PRINTF_ATTR(2, 3)
inline void log_error(const char* tag, const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    log_vmsg(LogLevel::Error, tag, fmt, args);
    va_end(args);
}

#undef WINTER_PRINTF_ATTR

} // namespace winter
