#include "core/Log.hpp"
#ifdef WINTER_SD_LOG
#include "core/SdLog.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

namespace winter {
namespace {

constexpr std::size_t kRingCapacity = 256u;
constexpr std::size_t kMaxLogUrlBytes = 1024u;
constexpr std::size_t kMaxLogTextBytes = 256u;

struct FixedRingSlot {
    std::uint64_t seq = 0u;
    LogLevel level = LogLevel::Info;
    char tag[16]{};
    char msg[256]{};
};

std::atomic<LogSinkFn> g_sink{nullptr};
std::atomic<int> g_min_level{std::to_underlying(LogLevel::Debug)};
std::mutex g_log_mutex;
std::array<FixedRingSlot, kRingCapacity> g_ring{};
std::uint64_t g_ring_next_seq = 1u;
std::size_t g_ring_head = 0u;
std::size_t g_ring_count = 0u;

#if !defined(__SWITCH__)
const char* level_label(LogLevel lvl) noexcept {
    switch (lvl) {
    case LogLevel::Debug:
        return "DBG";
    case LogLevel::Info:
        return "INF";
    case LogLevel::Warn:
        return "WRN";
    case LogLevel::Error:
        return "ERR";
    }
    return "LOG";
}
#endif

void copy_cstr_trunc(char* dst, std::size_t cap, std::string_view src) noexcept {
    if (!dst || cap == 0u) {
        return;
    }
    std::size_t n = std::min(src.size(), cap - 1u);
    if (n < src.size()) {
        while (n > 0u && (static_cast<unsigned char>(src[n]) & 0xC0u) == 0x80u) {
            --n;
        }
    }
    if (n > 0u) {
        std::memcpy(dst, src.data(), n);
    }
    dst[n] = '\0';
}

bool is_ascii_alnum(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9');
}

char to_ascii_lower(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch + ('a' - 'A'));
    }
    return ch;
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

bool is_key_boundary(std::string_view sv, std::size_t pos) noexcept {
    return pos == 0u || !is_ascii_alnum(sv[pos - 1u]);
}

bool is_value_terminator(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '&' || ch == ';' ||
           ch == ',' || ch == ')' || ch == ']' || ch == '}' || ch == '"' || ch == '\'' ||
           ch == '<' || ch == '>';
}

bool is_url_authority_delim(char ch) noexcept {
    return ch == '/' || ch == '?' || ch == '#' || ch == ' ' || ch == '\t' || ch == '\r' ||
           ch == '\n' || ch == '"' || ch == '\'' || ch == '<' || ch == '>' || ch == ')' ||
           ch == ']' || ch == '}';
}

std::string utf8_truncate_with_ellipsis(std::string_view s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return std::string(s);
    }
    if (max_bytes <= 3u) {
        return std::string(max_bytes, '.');
    }
    std::size_t cut = max_bytes - 3u;
    while (cut > 0u && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    std::string out(s.substr(0u, cut));
    out.append("...");
    return out;
}

std::string redact_host_home_paths(std::string_view input) {
    // Strip /home/<user>/ or /Users/<user>/ host filesystem prefixes so local usernames
    // never leak into diagnostic logs.
    std::string out;
    out.reserve(input.size());
    std::size_t i = 0u;
    while (i < input.size()) {
        std::size_t prefix_len = 0u;
        if (input.substr(i).starts_with("/home/")) {
            prefix_len = 6u;
        } else if (input.substr(i).starts_with("/Users/")) {
            prefix_len = 7u;
        }
        if (prefix_len > 0u) {
            std::size_t j = i + prefix_len;
            while (j < input.size() && input[j] != '/' && !is_value_terminator(input[j])) {
                ++j;
            }
            out.append("<home>");
            i = j;
            continue;
        }
        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string strip_embedded_url_userinfo(std::string_view input) {
    static constexpr std::string_view kSchemes[] = {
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
        std::size_t scheme_len = 0u;
        for (const std::string_view scheme : kSchemes) {
            if (match_ci_at(input, i, scheme)) {
                scheme_len = scheme.size();
                break;
            }
        }
        if (scheme_len > 0u) {
            out.append(input.substr(i, scheme_len));
            const std::size_t auth_start = i + scheme_len;
            std::size_t scan = auth_start;
            std::size_t last_at = std::string_view::npos;
            while (scan < input.size() && !is_url_authority_delim(input[scan])) {
                if (input[scan] == '@') {
                    last_at = scan;
                }
                ++scan;
            }
            i = (last_at != std::string_view::npos) ? (last_at + 1u) : auth_start;
            continue;
        }
        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string redact_secret_values(std::string_view sv) {
    static constexpr std::string_view kKvKeys[] = {
        "authorization",
        "password",
        "passwd",
        "secret",
        "cookie",
        "bearer",
        "token",
        "pass",
        "pwd",
        "auth",
    };

    std::string out;
    out.reserve(sv.size());
    std::size_t i = 0u;

    while (i < sv.size()) {
        bool handled = false;
        if (is_key_boundary(sv, i)) {
            for (const std::string_view kw : kKvKeys) {
                if (!match_ci_at(sv, i, kw)) {
                    continue;
                }
                std::size_t k = i + kw.size();
                while (k < sv.size() && (sv[k] == ' ' || sv[k] == '\t')) {
                    ++k;
                }
                if (k >= sv.size()) {
                    continue;
                }
                const char sep = sv[k];
                if (sep != '=' && sep != ':') {
                    continue;
                }
                std::size_t v = k + 1u;
                while (v < sv.size() && (sv[v] == ' ' || sv[v] == '\t')) {
                    ++v;
                }
                out.append(sv.substr(i, v - i));
                if (v < sv.size() && (sv[v] == '"' || sv[v] == '\'')) {
                    const char q = sv[v];
                    out.push_back(q);
                    ++v;
                    while (v < sv.size() && sv[v] != '\r' && sv[v] != '\n') {
                        if (sv[v] == '\\' && (v + 1u) < sv.size()) {
                            v += 2u;
                            continue;
                        }
                        if (sv[v] == q) {
                            break;
                        }
                        ++v;
                    }
                    out.append("***");
                    if (v < sv.size() && sv[v] == q) {
                        out.push_back(q);
                        ++v;
                    }
                } else {
                    while (v < sv.size() && !is_value_terminator(sv[v])) {
                        ++v;
                    }
                    out.append("***");
                }
                i = v;
                handled = true;
                break;
            }
        }
        if (handled) {
            continue;
        }
        out.push_back(sv[i]);
        ++i;
    }
    return out;
}

[[gnu::noinline]] void log_vmsg_emit(LogLevel lvl, const char* tag, const char* fmt,
                                     std::va_list args) {
    const char* safe_tag = (tag && tag[0] != '\0') ? tag : "APP";

    char stack_buf[1024];
    std::va_list args_copy;
    va_copy(args_copy, args);
    const int needed = std::vsnprintf(stack_buf, sizeof(stack_buf), fmt, args_copy);
    va_end(args_copy);

    std::string heap_buf;
    const char* raw_msg = stack_buf;
    if (needed < 0) {
        raw_msg = "<format error>";
    } else if (static_cast<std::size_t>(needed) >= sizeof(stack_buf)) {
        heap_buf.resize(static_cast<std::size_t>(needed) + 1u);
        std::vsnprintf(heap_buf.data(), heap_buf.size(), fmt, args);
        raw_msg = heap_buf.c_str();
    }

    const std::string sanitized = sanitize_text_for_log(raw_msg);

    std::lock_guard<std::mutex> lock(g_log_mutex);
    FixedRingSlot& slot = g_ring[g_ring_head];
    slot.seq = g_ring_next_seq++;
    slot.level = lvl;
    copy_cstr_trunc(slot.tag, sizeof(slot.tag), safe_tag);
    copy_cstr_trunc(slot.msg, sizeof(slot.msg), sanitized);
    g_ring_head = (g_ring_head + 1u) % kRingCapacity;
    if (g_ring_count < kRingCapacity) {
        ++g_ring_count;
    }

#ifdef WINTER_SD_LOG
    sdlog::enqueue(std::to_underlying(lvl), slot.tag, slot.msg);
#endif
    if (LogSinkFn sink = g_sink.load(std::memory_order_acquire); sink != nullptr) {
        sink(std::to_underlying(lvl), safe_tag, sanitized.c_str());
        return;
    }
#if defined(__SWITCH__)
    return;
#else
    std::fprintf(stderr, "[%s][%s] %s\n", level_label(lvl), safe_tag, sanitized.c_str());
    std::fflush(stderr);
#endif
}

} // namespace

void set_log_sink(LogSinkFn fn) noexcept {
    g_sink.store(fn, std::memory_order_release);
}

void set_min_log_level(LogLevel lvl) noexcept {
    g_min_level.store(std::to_underlying(lvl), std::memory_order_release);
}

LogLevel get_min_log_level() noexcept {
    return static_cast<LogLevel>(g_min_level.load(std::memory_order_acquire));
}

std::vector<RingLogEntry> get_recent_ring_logs(std::size_t max_entries) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::vector<RingLogEntry> out;
    if (g_ring_count == 0u || max_entries == 0u) {
        return out;
    }
    const std::size_t keep = std::min(g_ring_count, max_entries);
    const std::size_t oldest = (g_ring_head + kRingCapacity - g_ring_count) % kRingCapacity;
    const std::size_t skip = g_ring_count - keep;
    out.reserve(keep);
    for (std::size_t i = 0u; i < keep; ++i) {
        const FixedRingSlot& s = g_ring[(oldest + skip + i) % kRingCapacity];
        out.push_back(RingLogEntry{
            .seq = s.seq,
            .level = s.level,
            .tag = std::string(s.tag),
            .msg = std::string(s.msg),
        });
    }
    return out;
}

void clear_ring_logs() noexcept {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_ring.fill(FixedRingSlot{});
    g_ring_next_seq = 1u;
    g_ring_head = 0u;
    g_ring_count = 0u;
}

void log_vmsg(LogLevel lvl, const char* tag, const char* fmt, std::va_list args) {
    if (!fmt) {
        return;
    }
    if (std::to_underlying(lvl) < g_min_level.load(std::memory_order_acquire)) {
        return;
    }
    log_vmsg_emit(lvl, tag, fmt, args);
}

void log_msg(LogLevel lvl, const char* tag, const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    log_vmsg(lvl, tag, fmt, args);
    va_end(args);
}

std::string sanitize_url_for_log(std::string_view url) {
    if (url.empty()) {
        return {};
    }
    std::string s;
    s.reserve(url.size());
    for (char ch : url) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u < 0x20u || u == 0x7Fu) {
            continue;
        }
        s.push_back(ch);
    }
    if (s.empty()) {
        return {};
    }
    if (const std::size_t frag_pos = s.find('#'); frag_pos != std::string::npos) {
        s.resize(frag_pos);
    }
    std::size_t auth_start = std::string::npos;
    if (const std::size_t scheme_pos = s.find("://"); scheme_pos != std::string::npos) {
        auth_start = scheme_pos + 3u;
    } else if (s.size() >= 2u && s[0] == '/' && s[1] == '/') {
        auth_start = 2u;
    }
    if (auth_start != std::string::npos && auth_start < s.size()) {
        const std::size_t auth_end = s.find_first_of("/?", auth_start);
        const std::size_t end_idx = (auth_end == std::string::npos) ? s.size() : auth_end;
        const std::string_view auth(s.data() + auth_start, end_idx - auth_start);
        if (const std::size_t at_rel = auth.rfind('@'); at_rel != std::string_view::npos) {
            s.erase(auth_start, at_rel + 1u);
        }
    }
    if (const std::size_t q_pos = s.find('?'); q_pos != std::string::npos) {
        std::string out = s.substr(0u, q_pos + 1u);
        const std::string_view query(s.data() + q_pos + 1u, s.size() - (q_pos + 1u));
        std::size_t pos = 0u;
        bool first = true;
        while (pos <= query.size()) {
            const std::size_t amp = query.find('&', pos);
            const std::string_view part = (amp == std::string_view::npos)
                                              ? query.substr(pos)
                                              : query.substr(pos, amp - pos);
            if (!first) {
                out.push_back('&');
            }
            first = false;
            if (!part.empty()) {
                if (const std::size_t eq = part.find('='); eq != std::string_view::npos) {
                    out.append(part.substr(0u, eq));
                    out.append("=***");
                } else {
                    out.append(part);
                }
            }
            if (amp == std::string_view::npos) {
                break;
            }
            pos = amp + 1u;
        }
        s = std::move(out);
    }
    return utf8_truncate_with_ellipsis(s, kMaxLogUrlBytes);
}

std::string sanitize_text_for_log(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const std::string no_home = redact_host_home_paths(text);
    const std::string no_userinfo = strip_embedded_url_userinfo(no_home);
    const std::string redacted = redact_secret_values(no_userinfo);

    std::string cleaned;
    cleaned.reserve(redacted.size());
    for (char ch : redacted) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            cleaned.push_back(' ');
        } else if (u < 0x20u || u == 0x7Fu) {
            continue;
        } else {
            cleaned.push_back(ch);
        }
    }
    return utf8_truncate_with_ellipsis(cleaned, kMaxLogTextBytes);
}

} // namespace winter
