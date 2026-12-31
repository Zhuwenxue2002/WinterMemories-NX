#pragma once

#include "rhi/Deko3dBackend.hpp"
#include "rhi/FontAtlas.hpp"
#include "ui/Theme.hpp"

#include <cstdint>
#include <string_view>

namespace winter::ui {

// Cross-platform button bitmask matching libnx HidNpadButton_* 1:1 on Switch
// and deterministic synthetic input on host C++ tests.
namespace UiButton {
inline constexpr std::uint64_t A           = 1ULL << 0;
inline constexpr std::uint64_t B           = 1ULL << 1;
inline constexpr std::uint64_t X           = 1ULL << 2;
inline constexpr std::uint64_t Y           = 1ULL << 3;
inline constexpr std::uint64_t StickL      = 1ULL << 4;
inline constexpr std::uint64_t StickR      = 1ULL << 5;
inline constexpr std::uint64_t L           = 1ULL << 6;
inline constexpr std::uint64_t R           = 1ULL << 7;
inline constexpr std::uint64_t ZL          = 1ULL << 8;
inline constexpr std::uint64_t ZR          = 1ULL << 9;
inline constexpr std::uint64_t Plus        = 1ULL << 10;
inline constexpr std::uint64_t Minus       = 1ULL << 11;
inline constexpr std::uint64_t Left        = 1ULL << 12;
inline constexpr std::uint64_t Up          = 1ULL << 13;
inline constexpr std::uint64_t Right       = 1ULL << 14;
inline constexpr std::uint64_t Down        = 1ULL << 15;
inline constexpr std::uint64_t StickLLeft  = 1ULL << 16;
inline constexpr std::uint64_t StickLUp    = 1ULL << 17;
inline constexpr std::uint64_t StickLRight = 1ULL << 18;
inline constexpr std::uint64_t StickLDown  = 1ULL << 19;

inline constexpr std::uint64_t NavLeft  = Left | StickLLeft;
inline constexpr std::uint64_t NavUp    = Up | StickLUp;
inline constexpr std::uint64_t NavRight = Right | StickLRight;
inline constexpr std::uint64_t NavDown  = Down | StickLDown;
inline constexpr std::uint64_t AnyGamepad =
    A | B | X | Y | StickL | StickR | L | R | ZL | ZR | Plus | Minus |
    NavLeft | NavUp | NavRight | NavDown;
} // namespace UiButton

// Minimal three-line Chinese missing-data screen (the ONLY non-original screen in the product).
struct MissingDataScreen {
    static constexpr std::string_view kTitle = "\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2"; // 冬日狂想曲
    static constexpr std::string_view kMessage =
        "\xE6\x9C\xAA\xE6\x89\xBE\xE5\x88\xB0\xE6\xB8\xB8\xE6\x88\x8F\xE6\x95\xB0\xE6\x8D\xAE"; // 未找到游戏数据
    static constexpr std::string_view kExitHint = "\xE6\x8C\x89 + \xE9\x80\x80\xE5\x87\xBA"; // 按 + 退出
    static constexpr int kTitlePx = 26;
    static constexpr int kMessagePx = 18;
    static constexpr int kHintPx = 15;

    // Line rectangles inside the 1280x720 logical UI space, vertically centred as one block.
    static constexpr rhi::RectF title_rect() noexcept { return rhi::RectF{0.0f, 296.0f, 1280.0f, 40.0f}; }
    static constexpr rhi::RectF message_rect() noexcept { return rhi::RectF{0.0f, 344.0f, 1280.0f, 32.0f}; }
    static constexpr rhi::RectF hint_rect() noexcept { return rhi::RectF{0.0f, 392.0f, 1280.0f, 28.0f}; }
};

class UiKit {
public:
    // Draws the three-line missing-data screen (`冬日狂想曲` / `未找到游戏数据` / `按 + 退出`).
    static void draw_missing_data_screen(rhi::Deko3dBackend& rhi, rhi::FontAtlas* font,
                                         const ThemePalette& pal);
    static float measure_text(rhi::Deko3dBackend& rhi, rhi::FontAtlas* font,
                              std::string_view text, int pixel_size);
    static float draw_text(rhi::Deko3dBackend& rhi, rhi::FontAtlas* font,
                           std::string_view text, float x, float y, int pixel_size,
                           rhi::Color4 color, float max_width = 0.0f,
                           bool drop_shadow = false, bool outline = false);
    static void draw_text_centered(rhi::Deko3dBackend& rhi, rhi::FontAtlas* font,
                                   rhi::RectF rect, std::string_view text, int pixel_size,
                                   rhi::Color4 color, float pad_x = 8.0f);
    // Solid panel using two plain untextured quads (outer 1px border + inset fill; no SDF shader).
    static void draw_solid_panel(rhi::Deko3dBackend& rhi, rhi::RectF bounds,
                                 const ThemePalette& pal);
};

} // namespace winter::ui
