#include "ui/UiKit.hpp"

#include <algorithm>
#include <cmath>

#ifdef __SWITCH__
#include <switch.h>
static_assert(winter::ui::UiButton::A == HidNpadButton_A);
static_assert(winter::ui::UiButton::B == HidNpadButton_B);
static_assert(winter::ui::UiButton::X == HidNpadButton_X);
static_assert(winter::ui::UiButton::Y == HidNpadButton_Y);
static_assert(winter::ui::UiButton::StickL == HidNpadButton_StickL);
static_assert(winter::ui::UiButton::StickR == HidNpadButton_StickR);
static_assert(winter::ui::UiButton::L == HidNpadButton_L);
static_assert(winter::ui::UiButton::R == HidNpadButton_R);
static_assert(winter::ui::UiButton::Plus == HidNpadButton_Plus);
static_assert(winter::ui::UiButton::Minus == HidNpadButton_Minus);
static_assert(winter::ui::UiButton::Left == HidNpadButton_Left);
static_assert(winter::ui::UiButton::Up == HidNpadButton_Up);
static_assert(winter::ui::UiButton::Right == HidNpadButton_Right);
static_assert(winter::ui::UiButton::Down == HidNpadButton_Down);
#endif

namespace winter::ui {

namespace {

std::size_t utf8_char_len(std::string_view s, std::size_t pos) noexcept {
    if (pos >= s.size()) return 0u;
    const unsigned char b = static_cast<unsigned char>(s[pos]);
    std::size_t len = 1u;
    if ((b & 0xE0u) == 0xC0u) {
        len = 2u;
    } else if ((b & 0xF0u) == 0xE0u) {
        len = 3u;
    } else if ((b & 0xF8u) == 0xF0u) {
        len = 4u;
    }
    return std::min(len, s.size() - pos);
}

float fallback_measure_utf8(std::string_view text, int pixel_size) noexcept {
    const float px = static_cast<float>(std::max(10, pixel_size));
    float w = 0.0f;
    std::size_t i = 0u;
    while (i < text.size()) {
        const std::size_t clen = utf8_char_len(text, i);
        if (clen == 0u) break;
        const char ch = text[i];
        if (ch != '\n' && ch != '\r') {
            w += (clen == 1u) ? (px * 0.56f) : px;
        }
        i += clen;
    }
    return w;
}

} // namespace

float UiKit::measure_text(rhi::Deko3dBackend& rhi, rhi::FontAtlas* font,
                          std::string_view text, int pixel_size) {
    if (text.empty()) return 0.0f;
    if (font && font->active_page_count() > 0u) {
        const float w = font->measure_width(rhi, text, pixel_size);
        if (w > 0.0f) return w;
    }
    return fallback_measure_utf8(text, pixel_size);
}

float UiKit::draw_text(rhi::Deko3dBackend& rhi, rhi::FontAtlas* font,
                       std::string_view text, float x, float y, int pixel_size,
                       rhi::Color4 color, float max_width,
                       bool drop_shadow, bool outline) {
    if (!font || font->active_page_count() == 0u || text.empty()) {
        return 0.0f;
    }
    return font->draw_text(rhi, text, x, y, pixel_size, color, max_width, drop_shadow, outline);
}

void UiKit::draw_text_centered(rhi::Deko3dBackend& rhi, rhi::FontAtlas* font,
                               rhi::RectF rect, std::string_view text, int pixel_size,
                               rhi::Color4 color, float pad_x) {
    if (!font || font->active_page_count() == 0u || text.empty()) return;
    const float avail = std::max(8.0f, rect.w - pad_x * 2.0f);
    const float tw = measure_text(rhi, font, text, pixel_size);
    const float clamped_w = std::min(tw, avail);
    const float tx = std::round(rect.x + (rect.w - clamped_w) * 0.5f);
    const float ty = std::round(rect.y + (rect.h - static_cast<float>(pixel_size)) * 0.5f - 1.0f);
    font->draw_text(rhi, text, tx, ty, pixel_size, color, avail, false, false);
}

void UiKit::draw_missing_data_screen(rhi::Deko3dBackend& rhi, rhi::FontAtlas* font,
                                     const ThemePalette& pal) {
    draw_text_centered(rhi, font, MissingDataScreen::title_rect(), MissingDataScreen::kTitle,
                       MissingDataScreen::kTitlePx, pal.text_pure);
    draw_text_centered(rhi, font, MissingDataScreen::message_rect(), MissingDataScreen::kMessage,
                       MissingDataScreen::kMessagePx, pal.text_secondary);
    draw_text_centered(rhi, font, MissingDataScreen::hint_rect(), MissingDataScreen::kExitHint,
                       MissingDataScreen::kHintPx, pal.text_muted);
}

void UiKit::draw_solid_panel(rhi::Deko3dBackend& rhi, rhi::RectF bounds,
                             const ThemePalette& pal) {
    if (bounds.empty()) return;
    constexpr float kBorder = 1.0f;
    const rhi::RectF unit_uv{0.0f, 0.0f, 1.0f, 1.0f};
    rhi.draw_quad(bounds, unit_uv, 0u, pal.border_card, false);
    const rhi::RectF inner{bounds.x + kBorder, bounds.y + kBorder,
                           std::max(0.0f, bounds.w - kBorder * 2.0f),
                           std::max(0.0f, bounds.h - kBorder * 2.0f)};
    if (!inner.empty()) {
        rhi.draw_quad(inner, unit_uv, 0u, pal.bg_card, false);
    }
}

} // namespace winter::ui
