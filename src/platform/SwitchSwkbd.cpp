#include "platform/SwitchSwkbd.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>

#ifdef __SWITCH__
#include <switch.h>
#else
#include <mutex>
#endif

namespace winter::platform {

namespace {

// Decodes one UTF-8 sequence at `i`. Returns the byte length (1..4) of a valid, shortest-form,
// non-surrogate scalar value, or 0 when the sequence is malformed.
std::size_t valid_utf8_len(std::string_view s, std::size_t i, std::uint32_t& out_cp) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80u) {
        out_cp = b0;
        return 1u;
    }
    std::size_t len = 0u;
    std::uint32_t cp = 0u;
    std::uint32_t min_cp = 0u;
    if ((b0 & 0xE0u) == 0xC0u) {
        len = 2u;
        cp = b0 & 0x1Fu;
        min_cp = 0x80u;
    } else if ((b0 & 0xF0u) == 0xE0u) {
        len = 3u;
        cp = b0 & 0x0Fu;
        min_cp = 0x800u;
    } else if ((b0 & 0xF8u) == 0xF0u) {
        len = 4u;
        cp = b0 & 0x07u;
        min_cp = 0x10000u;
    } else {
        return 0u;
    }
    if (i + len > s.size()) return 0u;
    for (std::size_t k = 1u; k < len; ++k) {
        const auto bk = static_cast<unsigned char>(s[i + k]);
        if ((bk & 0xC0u) != 0x80u) return 0u;
        cp = (cp << 6) | (bk & 0x3Fu);
    }
    if (cp < min_cp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return 0u;
    out_cp = cp;
    return len;
}

inline bool is_control(std::uint32_t cp) noexcept {
    return cp < 0x20u || cp == 0x7Fu || (cp >= 0x80u && cp < 0xA0u) || cp == 0x2028u ||
           cp == 0x2029u;
}

inline bool is_space_cp(std::uint32_t cp) noexcept {
    return cp == 0x20u || cp == 0xA0u || cp == 0x3000u || (cp >= 0x2000u && cp <= 0x200Bu) ||
           cp == 0xFEFFu;
}

#ifndef __SWITCH__
std::mutex& host_mock_mutex() {
    static std::mutex m;
    return m;
}

SwkbdMockCallback& host_mock_slot() {
    static SwkbdMockCallback cb;
    return cb;
}

std::size_t& host_show_counter() {
    static std::size_t n = 0u;
    return n;
}
#endif

} // namespace

std::string SwitchSwkbd::sanitize_utf8(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    std::size_t i = 0u;
    while (i < in.size()) {
        std::uint32_t cp = 0u;
        const std::size_t len = valid_utf8_len(in, i, cp);
        if (len == 0u) {
            ++i; // drop malformed / overlong / surrogate bytes
            continue;
        }
        if (!is_control(cp)) out.append(in.substr(i, len));
        i += len;
    }
    return out;
}

std::size_t SwitchSwkbd::count_codepoints(std::string_view valid_utf8) noexcept {
    std::size_t n = 0u;
    for (const char c : valid_utf8) {
        if ((static_cast<unsigned char>(c) & 0xC0u) != 0x80u) ++n;
    }
    return n;
}

std::string SwitchSwkbd::truncate_codepoints(std::string_view valid_utf8, std::size_t max_chars) {
    std::size_t i = 0u;
    std::size_t n = 0u;
    while (i < valid_utf8.size() && n < max_chars) {
        std::uint32_t cp = 0u;
        const std::size_t len = valid_utf8_len(valid_utf8, i, cp);
        i += (len == 0u) ? 1u : len;
        ++n;
    }
    return std::string(valid_utf8.substr(0u, i));
}

bool SwitchSwkbd::is_blank(std::string_view valid_utf8) noexcept {
    std::size_t i = 0u;
    while (i < valid_utf8.size()) {
        std::uint32_t cp = 0u;
        const std::size_t len = valid_utf8_len(valid_utf8, i, cp);
        if (len == 0u) return false;
        if (!is_space_cp(cp)) return false;
        i += len;
    }
    return true;
}

std::size_t SwitchSwkbd::effective_max_chars(const SwkbdRequest& req) noexcept {
    return std::clamp<std::size_t>(req.max_chars, 1u, kMaxCharsLimit);
}

SwkbdResult SwitchSwkbd::finalize(bool submitted, std::string_view raw_text,
                                  const SwkbdRequest& req) {
    const std::size_t max_chars = effective_max_chars(req);
    SwkbdResult res{};
    res.submitted = submitted;
    std::string clean = sanitize_utf8(raw_text);
    if (!submitted || is_blank(clean)) {
        clean = sanitize_utf8(req.initial_text);
    }
    res.text = truncate_codepoints(clean, max_chars);
    return res;
}

#ifdef __SWITCH__
SwkbdResult SwitchSwkbd::show(const SwkbdRequest& req) {
    // CRITICAL: SwkbdConfig is > 5 KiB. It MUST live on the heap so this frame stays < 512 B
    // (Gate 5 audits every project function for a < 4096 B fixed stack frame).
    auto kbd = std::make_unique<SwkbdConfig>();
    if (R_FAILED(swkbdCreate(kbd.get(), 0))) {
        return finalize(false, {}, req);
    }
    const std::size_t max_chars = effective_max_chars(req);
    const std::string initial = truncate_codepoints(sanitize_utf8(req.initial_text), max_chars);

    swkbdConfigMakePresetDefault(kbd.get());
    swkbdConfigSetType(kbd.get(), SwkbdType_All);
    swkbdConfigSetReturnButtonFlag(kbd.get(), 0);
    swkbdConfigSetStringLenMin(kbd.get(), 0u);
    swkbdConfigSetStringLenMax(kbd.get(), static_cast<u32>(max_chars));
    swkbdConfigSetInitialCursorPos(kbd.get(), 1u);
    if (!req.header_text.empty()) swkbdConfigSetHeaderText(kbd.get(), req.header_text.c_str());
    if (!req.guide_text.empty()) swkbdConfigSetGuideText(kbd.get(), req.guide_text.c_str());
    if (!initial.empty()) swkbdConfigSetInitialText(kbd.get(), initial.c_str());

    // Heap output buffer: up to 4 UTF-8 bytes per UTF-16 unit (+ surrogate pairs) + NUL.
    std::string out((max_chars * 2u) * 4u + 1u, '\0');
    const Result rc = swkbdShow(kbd.get(), out.data(), out.size());
    swkbdClose(kbd.get());
    if (R_FAILED(rc)) {
        return finalize(false, {}, req);
    }
    out.resize(std::char_traits<char>::length(out.c_str()));
    return finalize(true, out, req);
}
#else
SwkbdResult SwitchSwkbd::show(const SwkbdRequest& req) {
    SwkbdMockCallback cb;
    {
        std::lock_guard<std::mutex> lk(host_mock_mutex());
        ++host_show_counter();
        cb = host_mock_slot();
    }
    if (!cb) {
        return finalize(true, req.initial_text, req);
    }
    const SwkbdResult raw = cb(req);
    return finalize(raw.submitted, raw.text, req);
}

void SwitchSwkbd::set_host_mock(SwkbdMockCallback cb) {
    std::lock_guard<std::mutex> lk(host_mock_mutex());
    host_mock_slot() = std::move(cb);
}

void SwitchSwkbd::clear_host_mock() {
    std::lock_guard<std::mutex> lk(host_mock_mutex());
    host_mock_slot() = nullptr;
}

std::size_t SwitchSwkbd::host_show_count() noexcept {
    std::lock_guard<std::mutex> lk(host_mock_mutex());
    return host_show_counter();
}
#endif

} // namespace winter::platform
