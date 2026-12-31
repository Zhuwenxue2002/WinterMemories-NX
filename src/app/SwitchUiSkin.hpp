#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace winter::app {

// Horizon OS `PlSharedFontType_NintendoExt` PUA icon codepoints (U+E0E0..U+E102),
// routed with priority in `MvFontRegistry` / `FontAtlas`.
namespace NxIcon {
inline constexpr std::string_view kA      = "\xEE\x83\xA0"; // U+E0E0 (A)
inline constexpr std::string_view kB      = "\xEE\x83\xA1"; // U+E0E1 (B)
inline constexpr std::string_view kX      = "\xEE\x83\xA2"; // U+E0E2 (X)
inline constexpr std::string_view kY      = "\xEE\x83\xA3"; // U+E0E3 (Y)
inline constexpr std::string_view kL      = "\xEE\x83\xA4"; // U+E0E4 (L)
inline constexpr std::string_view kR      = "\xEE\x83\xA5"; // U+E0E5 (R)
inline constexpr std::string_view kZL     = "\xEE\x83\xA6"; // U+E0E6 (ZL)
inline constexpr std::string_view kZR     = "\xEE\x83\xA7"; // U+E0E7 (ZR)
inline constexpr std::string_view kDpad   = "\xEE\x83\xAA"; // U+E0EA (D-Pad)
inline constexpr std::string_view kPlus   = "\xEE\x83\xAF"; // U+E0EF (+)
inline constexpr std::string_view kMinus  = "\xEE\x83\xB0"; // U+E0F0 (-)
inline constexpr std::string_view kLStick = "\xEE\x84\x81"; // U+E101 (L-Stick)
inline constexpr std::string_view kRStick = "\xEE\x84\x82"; // U+E102 (R-Stick)
} // namespace NxIcon

// Runtime-only `MvTextTransformFn` skin replacing all audited player-visible PC keyboard/mouse
// prompts (39 unique strings across 54 sites) and 16 untranslated Japanese UI labels with
// Switch-native phrasing & NintendoExt button icons harmonized 100% with locked A1-A4 controls.
// NEVER modifies read-only `样本/clean_v104/` and NEVER alters story prose or literal item text.
class SwitchUiSkin {
public:
    [[nodiscard]] static std::string transform_text(std::string_view raw_text);
    [[nodiscard]] static std::size_t rule_count() noexcept;
};

} // namespace winter::app
