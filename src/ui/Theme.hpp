#pragma once

#include "rhi/Types2D.hpp"

#include <algorithm>
#include <cstdint>

namespace winter::ui {

struct LayoutMetrics {
    static constexpr float kScreenW = 1280.0f;
    static constexpr float kScreenH = 720.0f;
};

// Single authoritative dark palette for WinterMemories.
// Every Color4 literal across src/ui/ and src/app/ lives exclusively in this file.
struct ThemePalette {
    // Constant base tones
    rhi::Color4 white_pure;
    rhi::Color4 black_pure;
    rhi::Color4 transparent;

    // Canvas & panel surfaces
    rhi::Color4 bg_canvas;
    rhi::Color4 bg_card;
    rhi::Color4 border_card;

    // Typography hierarchy
    rhi::Color4 text_pure;
    rhi::Color4 text_secondary;
    rhi::Color4 text_muted;

    // Virtual pointer / touch feedback
    rhi::Color4 cursor_fill;
    rhi::Color4 cursor_outline;
    rhi::Color4 cursor_halo; // High-contrast 1px dark outline baked around cursor sprites

    // Native Switch gamepad HUD badges & soft focus frame
    rhi::Color4 badge_pill_bg;
    rhi::Color4 badge_pill_border;
    rhi::Color4 badge_pill_shadow;
    rhi::Color4 badge_glyph_fg;
    rhi::Color4 badge_glyph_cutout;
    rhi::Color4 badge_accent_active;
    rhi::Color4 focus_frame_outer;
    rhi::Color4 focus_frame_inner;
    rhi::Color4 focus_frame_glow;

    // Position swap (Sw[78]) & Call Heroine (Sw[1636]) candidate destination hints
    rhi::Color4 position_hint_outer;
    rhi::Color4 position_hint_border;
    rhi::Color4 position_hint_fill;

    static constexpr ThemePalette dark() noexcept {
        ThemePalette p{};
        p.white_pure = rhi::Color4::rgba(255u, 255u, 255u, 255u);
        p.black_pure = rhi::Color4::rgba(0u, 0u, 0u, 255u);
        p.transparent = rhi::Color4::rgba(0u, 0u, 0u, 0u);

        p.bg_canvas = rhi::Color4::rgba(24u, 24u, 28u, 255u);
        p.bg_card = rhi::Color4::rgba(35u, 35u, 39u, 255u);
        p.border_card = rhi::Color4::rgba(255u, 255u, 255u, 16u);

        p.text_pure = rhi::Color4::rgba(255u, 255u, 255u, 255u);
        p.text_secondary = rhi::Color4::rgba(255u, 255u, 255u, 188u);
        p.text_muted = rhi::Color4::rgba(255u, 255u, 255u, 148u);

        p.cursor_fill = rhi::Color4::rgba(255u, 255u, 255u, 232u);
        p.cursor_outline = rhi::Color4::rgba(16u, 18u, 24u, 235u);
        p.cursor_halo = rhi::Color4::rgba(12u, 14u, 20u, 240u);

        p.badge_pill_bg = rhi::Color4::rgba(18u, 20u, 26u, 232u);
        p.badge_pill_border = rhi::Color4::rgba(255u, 255u, 255u, 72u);
        p.badge_pill_shadow = rhi::Color4::rgba(0u, 0u, 0u, 148u);
        p.badge_glyph_fg = rhi::Color4::rgba(255u, 255u, 255u, 248u);
        p.badge_glyph_cutout = rhi::Color4::rgba(18u, 20u, 26u, 255u);
        p.badge_accent_active = rhi::Color4::rgba(255u, 214u, 102u, 245u);
        p.focus_frame_outer = rhi::Color4::rgba(28u, 32u, 44u, 208u);
        p.focus_frame_inner = rhi::Color4::rgba(232u, 162u, 46u, 248u);
        p.focus_frame_glow = rhi::Color4::rgba(0u, 0u, 0u, 0u);

        p.position_hint_outer = rhi::Color4::rgba(18u, 36u, 58u, 168u);
        p.position_hint_border = rhi::Color4::rgba(120u, 206u, 255u, 215u);
        p.position_hint_fill = rhi::Color4::rgba(110u, 198u, 255u, 42u);
        return p;
    }

    // Dynamic runtime RGBA float [0..1] color converter for runtime sprite tint/fade.
    static constexpr rhi::Color4 dynamic_rgba(float r, float g, float b, float a) noexcept {
        auto to_u8 = [](float v) noexcept -> std::uint8_t {
            const float c = std::clamp(v * 255.0f, 0.0f, 255.0f);
            return static_cast<std::uint8_t>(c + 0.5f);
        };
        return rhi::Color4::rgba(to_u8(r), to_u8(g), to_u8(b), to_u8(a));
    }
};

} // namespace winter::ui
