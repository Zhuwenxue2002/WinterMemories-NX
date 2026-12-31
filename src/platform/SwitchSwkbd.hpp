#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace winter::platform {

// Request for the Horizon OS system software keyboard (libnx `swkbd` library applet).
// Used by the Phase 2 `111_InputForm` bridge (opening `Map021` actor naming).
struct SwkbdRequest {
    std::string header_text;  // e.g. "请输入主人公的名字"
    std::string guide_text;   // greyed placeholder shown when the field is empty (optional)
    std::string initial_text; // pre-filled default (e.g. "弟弟" or the current actor name)
    std::size_t max_chars = 4u; // maximum Unicode code points (>= 1)
};

// Result contract: `text` is ALWAYS valid UTF-8 without control characters and holds at most
// `max_chars` Unicode code points. Cancel -> {false, sanitized initial_text}; submit with an
// empty / whitespace-only string -> {true, sanitized initial_text} (empty-input fallback).
struct SwkbdResult {
    bool submitted = false;
    std::string text;
};

using SwkbdMockCallback = std::function<SwkbdResult(const SwkbdRequest&)>;

class SwitchSwkbd {
public:
    static constexpr std::size_t kMaxCharsLimit = 64u;

    // Blocks the calling (Core 0 main) thread while the system keyboard applet is shown.
    // Switch: heap-allocated `SwkbdConfig` (> 4 KiB) keeps this frame far below 512 B.
    // Host: invokes the registered deterministic mock, or returns the initial text when none.
    static SwkbdResult show(const SwkbdRequest& req);

    // Pure helpers (shared by the Switch path, the host mock path and unit tests).
    static std::string sanitize_utf8(std::string_view in);
    static std::size_t count_codepoints(std::string_view valid_utf8) noexcept;
    static std::string truncate_codepoints(std::string_view valid_utf8, std::size_t max_chars);
    static bool is_blank(std::string_view valid_utf8) noexcept;
    static SwkbdResult finalize(bool submitted, std::string_view raw_text, const SwkbdRequest& req);
    static std::size_t effective_max_chars(const SwkbdRequest& req) noexcept;

#ifndef __SWITCH__
    static void set_host_mock(SwkbdMockCallback cb);
    static void clear_host_mock();
    static std::size_t host_show_count() noexcept;
#endif
};

} // namespace winter::platform
