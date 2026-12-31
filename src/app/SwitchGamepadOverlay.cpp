#include "app/SwitchGamepadOverlay.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string_view>

namespace winter::app {

namespace {

constexpr float kCanvasW = static_cast<float>(mv::kMvLogicalW);
constexpr float kCanvasH = static_cast<float>(mv::kMvLogicalH);
constexpr float kClampMinX = 3.0f;
constexpr float kClampMaxX = 742.0f;
constexpr float kClampMinY = 3.0f;
constexpr float kClampMaxY = 397.0f;
constexpr float kFocusMinX = 2.0f;
constexpr float kFocusMaxX = 743.0f;
constexpr float kFocusMinY = 2.0f;
constexpr float kFocusMaxY = 398.0f;
constexpr int kLabelFontPx = 11;
constexpr int kSsaaGrid = 4;

enum class GlyphShape : std::uint8_t {
    LetterL = 0,
    LetterR = 1,
    CircleA = 2,
    CircleB = 3,
    CircleX = 4,
    CircleY = 5,
    CapZL = 6,
    CapZR = 7,
    CapLR = 8,
    CircleUpDown = 9,
    CircleLeftRight = 10,
    CircleDpad = 11,
};

inline std::uint32_t next_utf8_cp(std::string_view s, std::size_t& i) noexcept {
    if (i >= s.size()) return 0u;
    const unsigned char c0 = static_cast<unsigned char>(s[i++]);
    if (c0 < 0x80u) return c0;
    if ((c0 & 0xE0u) == 0xC0u && i < s.size()) {
        const unsigned char c1 = static_cast<unsigned char>(s[i++]);
        return ((c0 & 0x1Fu) << 6) | (c1 & 0x3Fu);
    }
    if ((c0 & 0xF0u) == 0xE0u && i + 1u < s.size()) {
        const unsigned char c1 = static_cast<unsigned char>(s[i++]);
        const unsigned char c2 = static_cast<unsigned char>(s[i++]);
        return ((c0 & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
    }
    if ((c0 & 0xF8u) == 0xF0u && i + 2u < s.size()) {
        const unsigned char c1 = static_cast<unsigned char>(s[i++]);
        const unsigned char c2 = static_cast<unsigned char>(s[i++]);
        const unsigned char c3 = static_cast<unsigned char>(s[i++]);
        return ((c0 & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) | ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
    }
    return 0xFFFDu;
}

inline float fast_len(float x, float y) noexcept {
    return std::sqrt(x * x + y * y);
}

inline float sd_segment(float px, float py, float ax, float ay, float bx, float by) noexcept {
    const float pax = px - ax;
    const float pay = py - ay;
    const float bax = bx - ax;
    const float bay = by - ay;
    const float denom = bax * bax + bay * bay;
    const float h = (denom > 1e-6f) ? std::clamp((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    return fast_len(pax - bax * h, pay - bay * h);
}

inline float sd_right_semi_arc(float px, float py, float cx, float cy, float r) noexcept {
    const float dx = px - cx;
    const float dy = py - cy;
    if (dx >= 0.0f) return std::fabs(fast_len(dx, dy) - r);
    return std::min(fast_len(dx, dy + r), fast_len(dx, dy - r));
}

inline float sd_round_box_4r(float px, float py, float hx, float hy,
                             float r_tl, float r_tr, float r_br, float r_bl) noexcept {
    float r = (px < 0.0f) ? ((py < 0.0f) ? r_tl : r_bl) : ((py < 0.0f) ? r_tr : r_br);
    r = std::min(r, std::min(hx, hy));
    const float qx = std::fabs(px) - hx + r;
    const float qy = std::fabs(py) - hy + r;
    const float ox = std::max(qx, 0.0f);
    const float oy = std::max(qy, 0.0f);
    return std::min(std::max(qx, qy), 0.0f) + fast_len(ox, oy) - r;
}

inline std::uint64_t compute_palette_key(const ui::ThemePalette& pal) noexcept {
    std::uint64_t h = 1469598103934665603ULL;
    auto mix = [&](const rhi::Color4& c) noexcept {
        h ^= static_cast<std::uint64_t>(c.pack_abgr());
        h *= 1099511628211ULL;
    };
    mix(pal.badge_pill_bg);
    mix(pal.badge_pill_border);
    mix(pal.badge_pill_shadow);
    mix(pal.badge_glyph_fg);
    mix(pal.badge_glyph_cutout);
    mix(pal.badge_accent_active);
    return h;
}

inline float sd_letter_L(float x, float y) noexcept {
    const float d1 = sd_segment(x, y, -0.44f, -0.76f, -0.44f, 0.76f);
    const float d2 = sd_segment(x, y, -0.44f, 0.76f, 0.52f, 0.76f);
    return std::min(d1, d2) - 0.21f;
}

inline float sd_letter_R(float x, float y) noexcept {
    float d = sd_segment(x, y, -0.50f, -0.76f, -0.50f, 0.76f);
    d = std::min(d, sd_segment(x, y, -0.50f, -0.76f, 0.12f, -0.76f));
    d = std::min(d, sd_segment(x, y, -0.50f, 0.04f, 0.12f, 0.04f));
    d = std::min(d, sd_right_semi_arc(x, y, 0.12f, -0.36f, 0.40f));
    d = std::min(d, sd_segment(x, y, 0.04f, 0.06f, 0.54f, 0.76f));
    return d - 0.20f;
}

inline float sd_letter_Z(float x, float y) noexcept {
    float d = sd_segment(x, y, -0.54f, -0.74f, 0.54f, -0.74f);
    d = std::min(d, sd_segment(x, y, 0.54f, -0.74f, -0.54f, 0.74f));
    d = std::min(d, sd_segment(x, y, -0.54f, 0.74f, 0.54f, 0.74f));
    return d - 0.20f;
}

inline float sd_letter_A(float x, float y) noexcept {
    float d = sd_segment(x, y, -0.56f, 0.74f, 0.0f, -0.76f);
    d = std::min(d, sd_segment(x, y, 0.0f, -0.76f, 0.56f, 0.74f));
    d = std::min(d, sd_segment(x, y, -0.33f, 0.24f, 0.33f, 0.24f));
    return d - 0.21f;
}

inline float sd_letter_B(float x, float y) noexcept {
    float d = sd_segment(x, y, -0.48f, -0.76f, -0.48f, 0.76f);
    d = std::min(d, sd_segment(x, y, -0.48f, -0.76f, 0.08f, -0.76f));
    d = std::min(d, sd_segment(x, y, -0.48f, -0.02f, 0.12f, -0.02f));
    d = std::min(d, sd_segment(x, y, -0.48f, 0.76f, 0.14f, 0.76f));
    d = std::min(d, sd_right_semi_arc(x, y, 0.08f, -0.39f, 0.37f));
    d = std::min(d, sd_right_semi_arc(x, y, 0.14f, 0.37f, 0.39f));
    return d - 0.19f;
}

inline float sd_letter_X(float x, float y) noexcept {
    const float d1 = sd_segment(x, y, -0.54f, -0.74f, 0.54f, 0.74f);
    const float d2 = sd_segment(x, y, 0.54f, -0.74f, -0.54f, 0.74f);
    return std::min(d1, d2) - 0.21f;
}

inline float sd_letter_Y(float x, float y) noexcept {
    float d = sd_segment(x, y, -0.56f, -0.74f, 0.0f, 0.04f);
    d = std::min(d, sd_segment(x, y, 0.56f, -0.74f, 0.0f, 0.04f));
    d = std::min(d, sd_segment(x, y, 0.0f, 0.04f, 0.0f, 0.76f));
    return d - 0.21f;
}

inline float sd_up_down_arrows(float x, float y) noexcept {
    float d = sd_segment(x, y, 0.0f, -0.72f, -0.46f, -0.18f);
    d = std::min(d, sd_segment(x, y, 0.0f, -0.72f, 0.46f, -0.18f));
    d = std::min(d, sd_segment(x, y, -0.46f, -0.18f, 0.46f, -0.18f));
    d = std::min(d, sd_segment(x, y, 0.0f, 0.72f, -0.46f, 0.18f));
    d = std::min(d, sd_segment(x, y, 0.0f, 0.72f, 0.46f, 0.18f));
    d = std::min(d, sd_segment(x, y, -0.46f, 0.18f, 0.46f, 0.18f));
    return d - 0.18f;
}

inline float sd_left_right_arrows(float x, float y) noexcept {
    float d = sd_segment(x, y, -0.72f, 0.0f, -0.18f, -0.46f);
    d = std::min(d, sd_segment(x, y, -0.72f, 0.0f, -0.18f, 0.46f));
    d = std::min(d, sd_segment(x, y, -0.18f, -0.46f, -0.18f, 0.46f));
    d = std::min(d, sd_segment(x, y, 0.72f, 0.0f, 0.18f, -0.46f));
    d = std::min(d, sd_segment(x, y, 0.72f, 0.0f, 0.18f, 0.46f));
    d = std::min(d, sd_segment(x, y, 0.18f, -0.46f, 0.18f, 0.46f));
    return d - 0.18f;
}

inline float sd_dpad_cross(float x, float y) noexcept {
    const float d1 = sd_round_box_4r(x, y, 0.68f, 0.24f, 0.08f, 0.08f, 0.08f, 0.08f);
    const float d2 = sd_round_box_4r(x, y, 0.24f, 0.68f, 0.08f, 0.08f, 0.08f, 0.08f);
    return std::min(d1, d2);
}

inline void blend_over(float& dr, float& dg, float& db, float& da,
                       const rhi::Color4& src, float cov) noexcept {
    const float sa = (static_cast<float>(src.a) / 255.0f) * std::clamp(cov, 0.0f, 1.0f);
    if (sa <= 1e-5f) return;
    const float sr = static_cast<float>(src.r) / 255.0f;
    const float sg = static_cast<float>(src.g) / 255.0f;
    const float sb = static_cast<float>(src.b) / 255.0f;
    const float out_a = sa + da * (1.0f - sa);
    if (out_a > 1e-5f) {
        dr = (sr * sa + dr * da * (1.0f - sa)) / out_a;
        dg = (sg * sa + dg * da * (1.0f - sa)) / out_a;
        db = (sb * sa + db * da * (1.0f - sa)) / out_a;
    }
    da = out_a;
}

inline void emit_solid_rect(mv::MvRenderFrame& frame, float x, float y, float w, float h,
                            const rhi::Color4& col) {
    if (w <= 0.0f || h <= 0.0f || col.a == 0u) return;
    mv::MvDrawCmd cmd{};
    cmd.kind = mv::MvDrawCmdKind::Quad;
    cmd.shader = mv::MvShaderKind::Quad;
    cmd.blend = mv::MvBlendMode::Normal;
    cmd.sampler = mv::MvSamplerMode::Linear;
    cmd.surface = 0u;
    cmd.is_solid = true;
    cmd.color = col;
    cmd.pos_xy[0] = x;     cmd.pos_xy[1] = y;
    cmd.pos_xy[2] = x + w; cmd.pos_xy[3] = y;
    cmd.pos_xy[4] = x + w; cmd.pos_xy[5] = y + h;
    cmd.pos_xy[6] = x;     cmd.pos_xy[7] = y + h;
    cmd.uv_xy[0] = 0.0f; cmd.uv_xy[1] = 0.0f;
    cmd.uv_xy[2] = 1.0f; cmd.uv_xy[3] = 0.0f;
    cmd.uv_xy[4] = 1.0f; cmd.uv_xy[5] = 1.0f;
    cmd.uv_xy[6] = 0.0f; cmd.uv_xy[7] = 1.0f;
    frame.commands.push_back(cmd);
}

inline void emit_outline_box(mv::MvRenderFrame& frame, float x, float y, float w, float h,
                             float t, const rhi::Color4& col) {
    emit_solid_rect(frame, x, y, w, t, col);
    emit_solid_rect(frame, x, y + h - t, w, t, col);
    emit_solid_rect(frame, x, y + t, t, std::max(0.0f, h - 2.0f * t), col);
    emit_solid_rect(frame, x + w - t, y + t, t, std::max(0.0f, h - 2.0f * t), col);
}

inline bool is_wide_cap_glyph(GlyphShape g) noexcept {
    return g == GlyphShape::CapZL || g == GlyphShape::CapZR || g == GlyphShape::CapLR;
}

inline bool has_skill_slot_target(const mv::MvUiInputState& ui) noexcept {
    for (const auto& t : ui.targets) {
        if (t.id <= -10 && t.id >= -14 && (t.has_click || t.has_hover)) return true;
    }
    return false;
}

} // namespace

struct SwitchGamepadOverlay::BadgeSpec {
    GlyphShape glyph = GlyphShape::CircleA;
    std::string_view label;
    int fixed_w = 0;
    int pill_h = 18;
    bool glyph_only = false;
};

SwitchGamepadOverlay::BadgeSpec SwitchGamepadOverlay::spec_of(BadgeKind k) noexcept {
    switch (k) {
    case BadgeKind::FocusA:         return {GlyphShape::CircleA, {}, 20, 18, true};
    case BadgeKind::HubMenuB:       return {GlyphShape::CircleB, "菜单", 0, 18, false};
    case BadgeKind::HubMenkoX:      return {GlyphShape::CircleX, "拍拍卡", 0, 18, false};
    case BadgeKind::SkillLR:        return {GlyphShape::CapLR, "切技能栏", 0, 18, false};
    case BadgeKind::SkillSelectY:   return {GlyphShape::CircleY, "选技能", 0, 18, false};
    case BadgeKind::SkillCastA:     return {GlyphShape::CircleA, "施放", 0, 18, false};
    case BadgeKind::ConfirmA:       return {GlyphShape::CircleA, "确认", 0, 18, false};
    case BadgeKind::PanelSelectA:   return {GlyphShape::CircleA, "瞬移", 0, 18, false};
    case BadgeKind::PanelPageB:     return {GlyphShape::CircleB, "翻页", 0, 18, false};
    case BadgeKind::HSceneGaugeZR:  return {GlyphShape::CapZR, "控条", 0, 18, false};
    case BadgeKind::HSceneLockZL:   return {GlyphShape::CapZL, "锁定", 0, 18, false};
    case BadgeKind::HSceneCumX:     return {GlyphShape::CircleX, "射精", 0, 18, false};
    case BadgeKind::HSceneCancelB:  return {GlyphShape::CircleB, "取消", 0, 18, false};
    case BadgeKind::HSceneFlipB:    return {GlyphShape::CircleB, "取消", 0, 18, false};
    case BadgeKind::SleepScrollLR:  return {GlyphShape::CapLR, "视角", 0, 18, false};
    case BadgeKind::SleepDragY:     return {GlyphShape::CircleY, "拖动", 0, 18, false};
    case BadgeKind::SleepStopB:     return {GlyphShape::CircleB, "停手", 0, 18, false};
    case BadgeKind::MathTierUpDown: return {GlyphShape::CircleUpDown, "选档", 0, 18, false};
    case BadgeKind::MathSubmitAB:   return {GlyphShape::CircleA, "/B 作答", 0, 18, false};
    case BadgeKind::DishTierUpDown: return {GlyphShape::CircleUpDown, "调档", 0, 18, false};
    case BadgeKind::DishLockZLB:    return {GlyphShape::CapZL, "/B 锁定", 0, 18, false};
    case BadgeKind::ManualHoldZR:   return {GlyphShape::CapZR, "手控", 0, 18, false};
    case BadgeKind::CalligraphyHold:return {GlyphShape::CapZR, "/A 运笔", 0, 18, false};
    case BadgeKind::PullUpHold:     return {GlyphShape::CapZR, "/A 发力", 0, 18, false};
    case BadgeKind::PullUpExitB:    return {GlyphShape::CircleB, "结束", 0, 18, false};
    case BadgeKind::CampRecipeLR:   return {GlyphShape::CapLR, "菜谱", 0, 18, false};
    case BadgeKind::CampStartA:     return {GlyphShape::CircleA, "开烤", 0, 18, false};
    case BadgeKind::CampExitB:      return {GlyphShape::CircleB, "离开", 0, 18, false};
    case BadgeKind::CampTimingA:    return {GlyphShape::CircleA, "/ZR 卡点", 0, 18, false};
    case BadgeKind::MenkoCardLR:    return {GlyphShape::CapLR, "换卡", 0, 18, false};
    case BadgeKind::MenkoEndB:      return {GlyphShape::CircleB, "结束", 0, 18, false};
    case BadgeKind::WaiterLaneLR:   return {GlyphShape::CircleLeftRight, "选道", 0, 18, false};
    case BadgeKind::WaiterThrowA:   return {GlyphShape::CircleA, "/ZR 抛盘", 0, 18, false};
    case BadgeKind::WaiterReloadB:  return {GlyphShape::CircleB, "/ZL 换盘", 0, 18, false};
    case BadgeKind::RingPegDpad:    return {GlyphShape::CircleDpad, "选桩", 0, 18, false};
    case BadgeKind::RingHoldA:      return {GlyphShape::CircleA, "/ZR 蓄力", 0, 18, false};
    case BadgeKind::ShootJumpDpad:  return {GlyphShape::CircleDpad, "跳靶", 0, 18, false};
    case BadgeKind::ShootFireA:     return {GlyphShape::CircleA, "/ZR 射击", 0, 18, false};
    case BadgeKind::FishCancelB:    return {GlyphShape::CircleB, "收杆", 0, 18, false};
    case BadgeKind::FishPullZR:     return {GlyphShape::CapZR, "/A 上提", 0, 18, false};
    case BadgeKind::MenkoHitA:      return {GlyphShape::CircleA, "/ZR 出击", 0, 18, false};
    case BadgeKind::DiaryPageLR:    return {GlyphShape::CapLR, "翻页", 0, 18, false};
    case BadgeKind::DiarySecretY:   return {GlyphShape::CircleY, "笔记", 0, 18, false};
    case BadgeKind::DiaryRedrawB:   return {GlyphShape::CircleB, "重画", 0, 18, false};
    case BadgeKind::CameraSnapA:    return {GlyphShape::CircleA, "/ZR 拍摄", 0, 18, false};
    case BadgeKind::CameraSlowZL:   return {GlyphShape::CapZL, "慢移", 0, 18, false};
    case BadgeKind::CameraExitB:    return {GlyphShape::CircleB, "收起", 0, 18, false};
    case BadgeKind::LaptopOffB:     return {GlyphShape::CircleB, "关机", 0, 18, false};
    case BadgeKind::SelectLR:       return {GlyphShape::CapLR, "切换", 0, 18, false};
    case BadgeKind::SelectConfirmA: return {GlyphShape::CircleA, "确定", 0, 18, false};
    case BadgeKind::AdvanceB:       return {GlyphShape::CircleB, "推进", 0, 18, false};
    case BadgeKind::Count:          break;
    }
    return BadgeSpec{};
}

void SwitchGamepadOverlay::set_font_registry(const mv::MvFontRegistry* fonts) noexcept {
    if (fonts_ != fonts) {
        fonts_ = fonts;
        cached_palette_key_ = 0u;
        cached_pill_w_.fill(0.0f);
    }
    last_had_skill_slot_ = false;
}

void SwitchGamepadOverlay::reset_persistent_atlas(const ui::ThemePalette& pal, bool fonts_ready) {
    atlas_rgba_.assign(
        static_cast<std::size_t>(kAtlasWidth) * static_cast<std::size_t>(kAtlasHeight) * 4u, 0u);
    slots_.clear();
    slots_.reserve(kBadgeKindCount + 12u);
    slot_index_.fill(-1);
    cached_pill_w_.fill(0.0f);
    atlas_pen_x_ = 1;
    atlas_pen_y_ = 1;
    atlas_row_h_ = 0;
    atlas_overflow_ = false;
    cached_fonts_ready_ = fonts_ready;
    cached_palette_key_ = compute_palette_key(pal);
    last_had_skill_slot_ = false;
}

bool SwitchGamepadOverlay::verify_all_badges_fit_atlas(const ui::ThemePalette& pal) {
    const bool fonts_ready = (fonts_ && fonts_->is_initialized());
    reset_persistent_atlas(pal, fonts_ready);
    for (std::size_t i = 0u; i < kBadgeKindCount; ++i) {
        const BadgeKind k = static_cast<BadgeKind>(i);
        const BadgeSpec sp = spec_of(k);
        const PlacedBadge b{k, false, 0.0f, 0.0f, measure_pill_width(k),
                            static_cast<float>(sp.pill_h)};
        ensure_atlas_for(&b, 1u, pal);
    }
    constexpr std::array<BadgeKind, 8> kAccentedKinds{{
        BadgeKind::HSceneLockZL,
        BadgeKind::HSceneCancelB,
        BadgeKind::SleepDragY,
        BadgeKind::DiarySecretY,
        BadgeKind::MathTierUpDown,
        BadgeKind::DishTierUpDown,
        BadgeKind::DishLockZLB,
        BadgeKind::SkillSelectY,
    }};
    for (BadgeKind k : kAccentedKinds) {
        const BadgeSpec sp = spec_of(k);
        const PlacedBadge b{k, true, 0.0f, 0.0f, measure_pill_width(k),
                            static_cast<float>(sp.pill_h)};
        ensure_atlas_for(&b, 1u, pal);
    }
    return !atlas_overflow_ && slots_.size() == (kBadgeKindCount + kAccentedKinds.size());
}

float SwitchGamepadOverlay::measure_pill_width(BadgeKind kind) {
    const std::size_t idx = static_cast<std::size_t>(kind);
    if (idx < kBadgeKindCount && cached_pill_w_[idx] > 0.0f) {
        return cached_pill_w_[idx];
    }
    const BadgeSpec sp = spec_of(kind);
    float w = 0.0f;
    if (sp.glyph_only || sp.fixed_w > 0) {
        w = static_cast<float>(sp.fixed_w);
    } else {
        const float icon_w = is_wide_cap_glyph(sp.glyph) ? 20.0f : 13.0f;
        float text_w = 0.0f;
        if (!sp.label.empty()) {
            if (fonts_ && fonts_->is_initialized()) {
                std::size_t i = 0u;
                while (i < sp.label.size()) {
                    const std::uint32_t cp = next_utf8_cp(sp.label, i);
                    if (cp == 0u) break;
                    mv::MvFontRegistry::RasterGlyph rg{};
                    if (fonts_->rasterize_glyph("GameFont", cp, kLabelFontPx, false, false, rg)) {
                        text_w += rg.advance;
                    } else {
                        text_w += (cp < 0x80u) ? 6.0f : 11.0f;
                    }
                }
            } else {
                std::size_t i = 0u;
                while (i < sp.label.size()) {
                    const std::uint32_t cp = next_utf8_cp(sp.label, i);
                    if (cp == 0u) break;
                    text_w += (cp < 0x80u) ? 6.0f : 11.0f;
                }
            }
        }
        w = std::ceil(6.0f + icon_w + 3.0f + text_w + 6.0f);
    }
    if (idx < kBadgeKindCount) cached_pill_w_[idx] = w;
    return w;
}

void SwitchGamepadOverlay::append_to_frame(const mv::MvUiInputState& ui, int focused_target_id,
                                           const ui::ThemePalette& pal, mv::MvRenderFrame& frame,
                                           int gauge_assist_tier) {
    last_badge_count_ = 0u;
    last_drew_focus_frame_ = false;
    last_candidate_hint_count_ = 0u;

    // Never draw over tutorial cards (handled natively in `switch_overrides/`), non-map scenes,
    // modal menus/choices, active dialogue, or screen fades.
    if (!ui.is_map_scene || ui.is_tutorial_overlay_active || ui.is_message_busy ||
        ui.has_blocking_message_window || ui.is_choice_or_menu || ui.has_closing_modal_window ||
        ui.is_screen_fading) {
        last_had_skill_slot_ = false;
        return;
    }
    if (ui.gameplay_mode == mv::MvGameplayMode::NormalHub &&
        (ui.has_active_dialogue_session ||
         (ui.is_picture_input_disabled && !ui.is_hub_transient_reload &&
          !ui.is_parallel_selector_active && !ui.is_call_heroine_placement &&
          ui.targets.empty()))) {
        last_had_skill_slot_ = false;
        return;
    }

    const bool fonts_ready = (fonts_ && fonts_->is_initialized());
    const std::uint64_t pal_key = compute_palette_key(pal);
    if (atlas_rgba_.empty() || fonts_ready != cached_fonts_ready_ ||
        pal_key != cached_palette_key_) {
        reset_persistent_atlas(pal, fonts_ready);
    }

    std::array<PlacedBadge, 16> badges{};
    std::size_t badge_count = 0u;
    auto append_badge = [&](PlacedBadge b) noexcept {
        if (badge_count < badges.size()) {
            badges[badge_count++] = b;
        }
    };

    // Per-mode non-colliding strip layout (all 8 audited native HUD rectangles cleared):
    //   - WaiterServe: bottom-left (8, 376) clearing waiter_title (0..119, 0..60), pic#97 (y<=366),
    //     and waiter_hold_meals (x>=253).
    //   - SleepDrag: vertical stack at left margin (8, 70) below Jikan_Glide (0..110, 0..60),
    //     left of TMMapHpGauge 觉醒值 (x>=120, y=0..42), and above bottom meters (y>=300).
    //   - RingToss: vertical stack at left margin (8, 68) below quoits_title (y<=60), left of pegs (x>=200)
    //     and clearing prize counters (x=135..415, y=5..45).
    //   - ShootingGallery: bottom (205, 376) right of shooting_board (x<=196), below bottom targets (y<=335),
    //     clearing pic#48 timer (200..290, 5..35).
    //   - DiaryScreen: vertical stack at left margin (8, 70) below Jikan_Diary (y<=60), left of diary page
    //     (x>=162) and clearing pic#18 D_TEXT header (128..384, 15..39).
    //   - HSceneGauge: top (168, 6) or (168, 46) when TMMapHpGauge gaugeT visible (200..550, 0..42),
    //     splitting pills around Map026 Modelsoundsensor exclusion gap x=348..428.
    //   - NormalHub: top (175, 6), shifting to (175, 46) when TMMapHpGauge gaugeT is visible.
    //   - MenkoMaint: top (210, 6) clearing pic#15 ◆改造拍拍卡 (95..195, 10..34).
    float strip_x = 175.0f;
    float strip_y = 6.0f;
    float strip_max_x = 575.0f;
    float strip_gap = 5.0f;
    bool vertical_stack = false;
    float skip_x_min = 0.0f;
    float skip_x_max = 0.0f;

    switch (ui.gameplay_mode) {
    case mv::MvGameplayMode::WaiterServe:
        strip_x = 8.0f;
        strip_y = 376.0f;
        strip_max_x = 250.0f;
        break;
    case mv::MvGameplayMode::SleepDrag:
        strip_x = 8.0f;
        strip_y = 70.0f;
        vertical_stack = true;
        break;
    case mv::MvGameplayMode::RingToss:
        strip_x = 8.0f;
        strip_y = 68.0f;
        vertical_stack = true;
        break;
    case mv::MvGameplayMode::ShootingGallery:
        strip_x = 205.0f;
        strip_y = 376.0f;
        strip_max_x = 737.0f;
        break;
    case mv::MvGameplayMode::DiaryScreen:
        strip_x = 8.0f;
        strip_y = 70.0f;
        vertical_stack = true;
        break;
    case mv::MvGameplayMode::HSceneGauge:
        strip_x = 168.0f;
        strip_y = ui.has_top_hp_gauge ? 46.0f : 6.0f;
        strip_max_x = ui.has_top_hp_gauge ? 690.0f : 632.0f;
        strip_gap = 4.0f;
        skip_x_min = 348.0f;
        skip_x_max = 428.0f;
        break;
    case mv::MvGameplayMode::NormalHub:
        if (ui.has_top_hp_gauge) {
            strip_x = 175.0f;
            strip_y = 46.0f;
            strip_max_x = 575.0f;
        }
        break;
    case mv::MvGameplayMode::MenkoMaint:
        strip_x = 210.0f;
        strip_y = 6.0f;
        strip_max_x = 575.0f;
        break;
    default:
        break;
    }

    auto push_strip = [&](BadgeKind kind, bool accent = false) {
        const BadgeSpec sp = spec_of(kind);
        const float pw = measure_pill_width(kind);
        const float ph = static_cast<float>(sp.pill_h);
        if (vertical_stack) {
            if (strip_y + ph <= kClampMaxY) {
                append_badge(PlacedBadge{kind, accent, strip_x, strip_y, pw, ph});
                strip_y += ph + 4.0f;
            }
            return;
        }
        if (skip_x_max > skip_x_min && strip_x < skip_x_max && (strip_x + pw) > skip_x_min) {
            strip_x = skip_x_max;
        }
        if (strip_x + pw <= strip_max_x) {
            append_badge(PlacedBadge{kind, accent, strip_x, strip_y, pw, ph});
            strip_x += pw + strip_gap;
        }
    };

    if (ui.gameplay_mode != mv::MvGameplayMode::NormalHub &&
        ui.gameplay_mode != mv::MvGameplayMode::HSceneGauge) {
        last_had_skill_slot_ = false;
    }

    switch (ui.gameplay_mode) {
    case mv::MvGameplayMode::NormalHub:
        if (ui.is_call_heroine_placement) {
            last_had_skill_slot_ = false;
            push_strip(BadgeKind::ConfirmA);
            push_strip(BadgeKind::HSceneCancelB, true);
        } else if (ui.is_parallel_selector_active) {
            last_had_skill_slot_ = false;
            push_strip(BadgeKind::HSceneCancelB);
        } else if (ui.is_skill_following) {
            last_had_skill_slot_ = false;
            push_strip(BadgeKind::SkillCastA);
            push_strip(BadgeKind::HSceneCancelB, true);
        } else if (ui.hub_shortcuts_active &&
                   (!ui.is_picture_input_disabled || ui.is_hub_transient_reload)) {
            if (ui.map_id == 10) {
                push_strip(BadgeKind::HubMenuB);
            }
            if (ui.can_switch_skill_tab) {
                push_strip(BadgeKind::SkillLR);
            }
            const bool has_skill_now = !ui.is_position_swap && has_skill_slot_target(ui);
            const bool show_skill_select =
                !ui.is_position_swap &&
                (has_skill_now || (ui.is_skill_tab_switching && last_had_skill_slot_));
            if (!ui.is_skill_tab_switching) {
                last_had_skill_slot_ = has_skill_now;
            }
            if (show_skill_select) {
                push_strip(BadgeKind::SkillSelectY);
            }
            if (ui.can_menko_challenge && focused_target_id >= 20 && focused_target_id <= 25) {
                for (const auto& t : ui.targets) {
                    if (t.id == focused_target_id) {
                        if (t.has_right_click) {
                            push_strip(BadgeKind::HubMenkoX);
                        }
                        break;
                    }
                }
            }
        } else {
            last_had_skill_slot_ = false;
        }
        break;
    case mv::MvGameplayMode::RightPanelPage1:
    case mv::MvGameplayMode::RightPanelPage2:
        push_strip(BadgeKind::PanelSelectA);
        push_strip(BadgeKind::PanelPageB);
        break;
    case mv::MvGameplayMode::HSceneGauge:
        if (ui.is_position_swap) {
            last_had_skill_slot_ = false;
            push_strip(BadgeKind::ConfirmA);
            push_strip(BadgeKind::HSceneCancelB, true);
        } else if (ui.is_skill_following) {
            last_had_skill_slot_ = false;
            push_strip(BadgeKind::HSceneGaugeZR);
            push_strip(BadgeKind::HSceneLockZL, ui.is_gauge_locked);
            if (ui.can_manual_cum) {
                push_strip(BadgeKind::HSceneCumX);
            }
            push_strip(BadgeKind::SkillCastA);
            push_strip(BadgeKind::HSceneCancelB, true);
        } else {
            push_strip(BadgeKind::HSceneGaugeZR);
            push_strip(BadgeKind::HSceneLockZL, ui.is_gauge_locked);
            if (ui.can_manual_cum) {
                push_strip(BadgeKind::HSceneCumX);
            }
            if (ui.can_switch_skill_tab) {
                push_strip(BadgeKind::SkillLR);
            }
            const bool has_skill_now = has_skill_slot_target(ui);
            const bool show_skill_select =
                has_skill_now || (ui.is_skill_tab_switching && last_had_skill_slot_);
            if (!ui.is_skill_tab_switching) {
                last_had_skill_slot_ = has_skill_now;
            }
            if (show_skill_select) {
                push_strip(BadgeKind::SkillSelectY);
            }
        }
        break;
    case mv::MvGameplayMode::SleepDrag:
        push_strip(BadgeKind::SleepScrollLR);
        if (ui.is_picture_drag_active) push_strip(BadgeKind::SleepDragY, true);
        push_strip(BadgeKind::SleepStopB);
        break;
    case mv::MvGameplayMode::CameraAim:
        push_strip(BadgeKind::CameraSnapA);
        push_strip(BadgeKind::CameraSlowZL);
        push_strip(BadgeKind::CameraExitB);
        break;
    case mv::MvGameplayMode::DiaryScreen: {
        push_strip(BadgeKind::DiaryPageLR);
        bool has_secret_pic = false;
        for (const auto& t : ui.targets) {
            if (t.id == 17) {
                has_secret_pic = true;
                break;
            }
        }
        if (has_secret_pic) {
            push_strip(BadgeKind::DiarySecretY, ui.is_diary_secret);
        }
        push_strip(BadgeKind::DiaryRedrawB);
        break;
    }
    case mv::MvGameplayMode::LaptopApp:
        push_strip(BadgeKind::SelectConfirmA);
        push_strip(BadgeKind::LaptopOffB);
        break;
    case mv::MvGameplayMode::Calligraphy:
        push_strip(BadgeKind::CalligraphyHold);
        break;
    case mv::MvGameplayMode::MathDrill:
        push_strip(BadgeKind::MathTierUpDown, gauge_assist_tier > 0);
        push_strip(BadgeKind::MathSubmitAB);
        push_strip(BadgeKind::ManualHoldZR);
        break;
    case mv::MvGameplayMode::Dishwash:
        push_strip(BadgeKind::DishTierUpDown, gauge_assist_tier > 0);
        push_strip(BadgeKind::DishLockZLB, ui.is_gauge_locked);
        push_strip(BadgeKind::ManualHoldZR);
        break;
    case mv::MvGameplayMode::PullUp:
        push_strip(BadgeKind::PullUpHold);
        push_strip(BadgeKind::PullUpExitB);
        break;
    case mv::MvGameplayMode::CampfireSelect:
        push_strip(BadgeKind::CampRecipeLR);
        push_strip(BadgeKind::CampStartA);
        push_strip(BadgeKind::CampExitB);
        break;
    case mv::MvGameplayMode::CampfireCook:
        push_strip(BadgeKind::CampTimingA);
        break;
    case mv::MvGameplayMode::MenkoMaint:
        push_strip(BadgeKind::MenkoCardLR);
        push_strip(BadgeKind::SelectConfirmA);
        push_strip(BadgeKind::MenkoEndB);
        break;
    case mv::MvGameplayMode::WaiterServe:
        push_strip(BadgeKind::WaiterLaneLR);
        push_strip(BadgeKind::WaiterThrowA);
        push_strip(BadgeKind::WaiterReloadB);
        break;
    case mv::MvGameplayMode::RingToss:
        push_strip(BadgeKind::RingPegDpad);
        push_strip(BadgeKind::RingHoldA);
        break;
    case mv::MvGameplayMode::ShootingGallery:
        push_strip(BadgeKind::ShootJumpDpad);
        push_strip(BadgeKind::ShootFireA);
        break;
    case mv::MvGameplayMode::FishingWait:
        push_strip(BadgeKind::FishCancelB);
        break;
    case mv::MvGameplayMode::FishingHit:
        push_strip(BadgeKind::FishPullZR);
        push_strip(BadgeKind::DishLockZLB, ui.is_gauge_locked);
        break;
    case mv::MvGameplayMode::MenkoBattle:
        push_strip(BadgeKind::MenkoHitA);
        break;
    case mv::MvGameplayMode::CharacterSelect:
        push_strip(BadgeKind::SelectLR);
        push_strip(BadgeKind::SelectConfirmA);
        break;
    case mv::MvGameplayMode::RightClickAdvance:
        push_strip(BadgeKind::AdvanceB);
        break;
    }

    // Soft translucent pale-blue candidate destination outlines during placement modes
    // (Sw[78] H-scene position swap & Sw[1636] Call Heroine). Drawn BEFORE the active
    // warm-gold focus frame so active focus + [A] badge + native Pic #97 sit cleanly on top.
    const bool is_placement_mode = ui.is_position_swap || ui.is_call_heroine_placement;
    if (is_placement_mode) {
        for (const auto& t : ui.targets) {
            if (t.id > -100 || t.id == focused_target_id) continue;
            if (t.rect.w < 4.0f || t.rect.h < 4.0f) continue;
            const float hx = std::clamp(t.rect.x, kFocusMinX + 1.0f, kFocusMaxX - 7.0f);
            const float hy = std::clamp(t.rect.y, kFocusMinY + 1.0f, kFocusMaxY - 7.0f);
            const float hx1 = std::clamp(t.rect.x + t.rect.w, hx + 6.0f, kFocusMaxX - 1.0f);
            const float hy1 = std::clamp(t.rect.y + t.rect.h, hy + 6.0f, kFocusMaxY - 1.0f);
            const float hw = hx1 - hx;
            const float hh = hy1 - hy;
            emit_solid_rect(frame, hx, hy, hw, hh, pal.position_hint_fill);
            emit_outline_box(frame, hx - 1.0f, hy - 1.0f, hw + 2.0f, hh + 2.0f, 1.0f,
                             pal.position_hint_outer);
            emit_outline_box(frame, hx, hy, hw, hh, 1.5f, pal.position_hint_border);
            ++last_candidate_hint_count_;
        }
    }

    // Soft warm-gold focus frame + [A] badge for D-pad snapped target (never double-highlighted
    // in RightPanelPage1/2 which already draws native Pic #99 Rightselectionwhite).
    const bool allow_focus_frame =
        (focused_target_id != 0) &&
        (ui.gameplay_mode != mv::MvGameplayMode::RightPanelPage1) &&
        (ui.gameplay_mode != mv::MvGameplayMode::RightPanelPage2) &&
        (ui.gameplay_mode != mv::MvGameplayMode::WaiterServe) &&
        (ui.gameplay_mode != mv::MvGameplayMode::RingToss) &&
        (ui.gameplay_mode != mv::MvGameplayMode::ShootingGallery);

    if (allow_focus_frame) {
        const mv::MvInteractiveTarget* focus = nullptr;
        for (const auto& t : ui.targets) {
            if (t.id == focused_target_id) {
                focus = &t;
                break;
            }
        }
        if (focus && focus->rect.w >= 4.0f && focus->rect.h >= 4.0f) {
            // Expand the double-ring focus frame cleanly OUTSIDE the target rect (4px exterior
            // breathing room, transparent interior) so dark calligraphy on bright backgrounds
            // (Map017 Title, Map004 Diary) never washes out or clips strokes.
            constexpr float kFocusPad = 4.0f;
            const float fx =
                std::clamp(focus->rect.x - kFocusPad, kFocusMinX + 1.0f, kFocusMaxX - 7.0f);
            const float fy =
                std::clamp(focus->rect.y - kFocusPad, kFocusMinY + 1.0f, kFocusMaxY - 7.0f);
            const float fx1 =
                std::clamp(focus->rect.x + focus->rect.w + kFocusPad, fx + 6.0f, kFocusMaxX - 1.0f);
            const float fy1 =
                std::clamp(focus->rect.y + focus->rect.h + kFocusPad, fy + 6.0f, kFocusMaxY - 1.0f);
            const float fw = fx1 - fx;
            const float fh = fy1 - fy;
            if (pal.focus_frame_glow.a > 0u) {
                emit_solid_rect(frame, fx, fy, fw, fh, pal.focus_frame_glow);
            }
            emit_outline_box(frame, fx - 1.0f, fy - 1.0f, fw + 2.0f, fh + 2.0f, 1.0f,
                             pal.focus_frame_outer);
            emit_outline_box(frame, fx, fy, fw, fh, 1.5f, pal.focus_frame_inner);
            last_drew_focus_frame_ = true;

            // Place the [A] circle badge cleanly OUTSIDE the focus frame (right side preferred,
            // flipping left or vertically when near canvas edges) so it never covers button text,
            // decorative dashes (`— 开始游戏 —`), or navigation arrow icons.
            const BadgeSpec sp_a = spec_of(BadgeKind::FocusA);
            const float aw = static_cast<float>(sp_a.fixed_w);
            const float ah = static_cast<float>(sp_a.pill_h);
            constexpr float kBadgeGap = 4.0f;
            float ax = fx + fw + kBadgeGap;
            float ay = std::clamp(fy + (fh - ah) * 0.5f, kClampMinY, kClampMaxY - ah);
            if (ax + aw > kClampMaxX) {
                const float left_ax = fx - kBadgeGap - aw;
                if (left_ax >= kClampMinX) {
                    ax = left_ax;
                } else {
                    ax = std::clamp(fx + fw - aw, kClampMinX, kClampMaxX - aw);
                    if (fy - kBadgeGap - ah >= kClampMinY) {
                        ay = fy - kBadgeGap - ah;
                    } else if (fy + fh + kBadgeGap + ah <= kClampMaxY) {
                        ay = fy + fh + kBadgeGap;
                    }
                }
            }
            append_badge(PlacedBadge{BadgeKind::FocusA, false, ax, ay, aw, ah});
        }
    }

    // Closed-loop MathDrill / Dishwash target tier highlight marker along H_Lgauge (Pic #16).
    if (gauge_assist_tier >= 1 && gauge_assist_tier <= 3 &&
        (ui.gameplay_mode == mv::MvGameplayMode::MathDrill ||
         ui.gameplay_mode == mv::MvGameplayMode::Dishwash)) {
        const float gx = (ui.gauge_rect.w > 4.0f) ? ui.gauge_rect.x : 700.0f;
        const float gw = (ui.gauge_rect.w > 4.0f) ? ui.gauge_rect.w : 42.0f;
        // Map tier 1/2/3 onto exact Var[180] Y centers (tier 1: ~312, tier 2: ~260, tier 3: ~214)
        const float ty = (gauge_assist_tier == 1) ? 312.0f
                       : (gauge_assist_tier == 2) ? 260.0f
                                                  : 214.0f;
        const float bx = std::clamp(gx - 3.0f, kFocusMinX, kFocusMaxX - 10.0f);
        const float bw = std::min(gw + 6.0f, kFocusMaxX - bx);
        emit_outline_box(frame, bx, ty - 7.0f, bw, 14.0f, 1.5f, pal.badge_accent_active);
    }

    if (badge_count == 0u) return;

    ensure_atlas_for(badges.data(), badge_count, pal);
    if (atlas_rgba_.empty() || slots_.empty()) return;

    if (!frame.surfaces.contains(kOverlaySurfaceId)) {
        mv::MvSurfaceView view{};
        view.id = kOverlaySurfaceId;
        view.dirty_gen = atlas_dirty_gen_;
        view.width = kAtlasWidth;
        view.height = kAtlasHeight;
        view.rgba = atlas_rgba_.data();
        view.canvas = nullptr;
        frame.surfaces.insert_or_assign(kOverlaySurfaceId, view);
    }

    const float inv_atlas_w = 1.0f / static_cast<float>(kAtlasWidth);
    const float inv_atlas_h = 1.0f / static_cast<float>(kAtlasHeight);
    for (std::size_t bi = 0u; bi < badge_count; ++bi) {
        const PlacedBadge& b = badges[bi];
        const std::size_t key_idx =
            static_cast<std::size_t>(b.kind) * 2u + (b.active_accent ? 1u : 0u);
        if (key_idx >= slot_index_.size()) continue;
        const std::int16_t sidx = slot_index_[key_idx];
        if (sidx < 0 || static_cast<std::size_t>(sidx) >= slots_.size()) continue;
        const AtlasSlot& slot = slots_[static_cast<std::size_t>(sidx)];

        const float dx = std::floor(b.x) - 1.0f;
        const float dy = std::floor(b.y) - 1.0f;
        const float dw = static_cast<float>(slot.cell_w);
        const float dh = static_cast<float>(slot.cell_h);
        const float u0 = static_cast<float>(slot.atlas_x) * inv_atlas_w;
        const float v0 = static_cast<float>(slot.atlas_y) * inv_atlas_h;
        const float u1 = static_cast<float>(slot.atlas_x + slot.cell_w) * inv_atlas_w;
        const float v1 = static_cast<float>(slot.atlas_y + slot.cell_h) * inv_atlas_h;

        mv::MvDrawCmd cmd{};
        cmd.kind = mv::MvDrawCmdKind::Quad;
        cmd.shader = mv::MvShaderKind::Quad;
        cmd.blend = mv::MvBlendMode::Normal;
        cmd.sampler = mv::MvSamplerMode::Linear;
        cmd.surface = kOverlaySurfaceId;
        cmd.is_solid = false;
        cmd.color = pal.white_pure;
        cmd.pos_xy[0] = dx;      cmd.pos_xy[1] = dy;
        cmd.pos_xy[2] = dx + dw; cmd.pos_xy[3] = dy;
        cmd.pos_xy[4] = dx + dw; cmd.pos_xy[5] = dy + dh;
        cmd.pos_xy[6] = dx;      cmd.pos_xy[7] = dy + dh;
        cmd.uv_xy[0] = u0; cmd.uv_xy[1] = v0;
        cmd.uv_xy[2] = u1; cmd.uv_xy[3] = v0;
        cmd.uv_xy[4] = u1; cmd.uv_xy[5] = v1;
        cmd.uv_xy[6] = u0; cmd.uv_xy[7] = v1;
        cmd.uv_clamp[0] = u0; cmd.uv_clamp[1] = v0;
        cmd.uv_clamp[2] = u1; cmd.uv_clamp[3] = v1;
        frame.commands.push_back(cmd);
        ++last_badge_count_;
    }
}

void SwitchGamepadOverlay::ensure_atlas_for(const PlacedBadge* badges, std::size_t count,
                                            const ui::ThemePalette& pal) {
    bool any_added = false;
    for (std::size_t i = 0u; i < count; ++i) {
        const PlacedBadge& b = badges[i];
        const std::size_t key_idx =
            static_cast<std::size_t>(b.kind) * 2u + (b.active_accent ? 1u : 0u);
        if (key_idx >= slot_index_.size() || slot_index_[key_idx] >= 0) continue;

        AtlasSlot s{};
        s.kind = b.kind;
        s.active_accent = b.active_accent;
        s.pill_w = std::max(14, static_cast<int>(std::ceil(b.w)));
        s.pill_h = std::max(14, static_cast<int>(std::ceil(b.h)));
        s.cell_w = s.pill_w + 2;
        s.cell_h = s.pill_h + 3;

        if (atlas_pen_x_ + s.cell_w + 1 > kAtlasWidth) {
            atlas_pen_x_ = 1;
            atlas_pen_y_ += atlas_row_h_ + 2;
            atlas_row_h_ = 0;
        }
        if (atlas_pen_y_ + s.cell_h + 1 > kAtlasHeight) {
            atlas_overflow_ = true;
            continue;
        }
        s.atlas_x = atlas_pen_x_;
        s.atlas_y = atlas_pen_y_;
        atlas_pen_x_ += s.cell_w + 2;
        atlas_row_h_ = std::max(atlas_row_h_, s.cell_h);

        rasterize_badge_into_atlas(s, pal);
        slot_index_[key_idx] = static_cast<std::int16_t>(slots_.size());
        slots_.push_back(s);
        any_added = true;
    }

    if (any_added) {
        ++atlas_dirty_gen_;
    }
}

void SwitchGamepadOverlay::rasterize_badge_into_atlas(const AtlasSlot& slot,
                                                      const ui::ThemePalette& pal) {
    const BadgeSpec sp = spec_of(slot.kind);
    const rhi::Color4 glyph_fg = slot.active_accent ? pal.badge_accent_active : pal.badge_glyph_fg;
    const rhi::Color4 border_col =
        slot.active_accent ? pal.badge_accent_active : pal.badge_pill_border;

    const float pw = static_cast<float>(slot.pill_w);
    const float ph = static_cast<float>(slot.pill_h);
    const float cx = 1.0f + pw * 0.5f;
    const float cy = 1.0f + ph * 0.5f;
    const float hx = pw * 0.5f;
    const float hy = ph * 0.5f;
    const float rr = hy;

    const bool wide_cap = is_wide_cap_glyph(sp.glyph);
    const float cap_hx = 9.5f;
    const float cap_hy = 6.0f;
    const float icon_r = 6.2f;
    const float icon_r_sq = icon_r * icon_r;
    const float icon_cx = sp.glyph_only ? cx : (1.0f + 6.0f + (wide_cap ? cap_hx : icon_r));
    const float icon_cy = cy;

    // Precompute constant interior color (pill background composited over 1px drop shadow)
    // for flat interior pixels outside the rounded ends and glyph bounding box.
    float flat_r = 0.0f, flat_g = 0.0f, flat_b = 0.0f, flat_a = 0.0f;
    blend_over(flat_r, flat_g, flat_b, flat_a, pal.badge_pill_shadow, 1.0f);
    blend_over(flat_r, flat_g, flat_b, flat_a, pal.badge_pill_bg, 1.0f);
    const std::uint8_t flat_rgba[4] = {
        static_cast<std::uint8_t>(std::clamp(flat_r * 255.0f + 0.5f, 0.0f, 255.0f)),
        static_cast<std::uint8_t>(std::clamp(flat_g * 255.0f + 0.5f, 0.0f, 255.0f)),
        static_cast<std::uint8_t>(std::clamp(flat_b * 255.0f + 0.5f, 0.0f, 255.0f)),
        static_cast<std::uint8_t>(std::clamp(flat_a * 255.0f + 0.5f, 0.0f, 255.0f)),
    };

    const float inner_x_min = std::max(cx - (hx - rr) + 1.0f,
                                       icon_cx + (wide_cap ? cap_hx : icon_r) + 1.0f);
    const float inner_x_max = cx + (hx - rr) - 1.0f;
    const float inner_y_min = cy - hy + 1.0f;
    const float inner_y_max = cy + hy - 1.0f;
    const float glyph_bb_hx = (wide_cap ? cap_hx : icon_r) + 1.0f;
    const float glyph_bb_hy = (wide_cap ? cap_hy : icon_r) + 1.0f;

    constexpr float inv_samples = 1.0f / static_cast<float>(kSsaaGrid * kSsaaGrid);

    for (int ly = 0; ly < slot.cell_h; ++ly) {
        const int ay = slot.atlas_y + ly;
        if (ay < 0 || ay >= kAtlasHeight) continue;
        const float ly_f = static_cast<float>(ly);
        const bool y_flat = (ly_f >= inner_y_min && (ly_f + 1.0f) <= inner_y_max);
        const bool y_near_glyph = (ly_f + 1.0f >= icon_cy - glyph_bb_hy &&
                                   ly_f <= icon_cy + glyph_bb_hy);

        for (int lx = 0; lx < slot.cell_w; ++lx) {
            const int ax = slot.atlas_x + lx;
            if (ax < 0 || ax >= kAtlasWidth) continue;
            const float lx_f = static_cast<float>(lx);

            if (y_flat && lx_f >= inner_x_min && (lx_f + 1.0f) <= inner_x_max) {
                const std::size_t idx =
                    (static_cast<std::size_t>(ay) * static_cast<std::size_t>(kAtlasWidth) +
                     static_cast<std::size_t>(ax)) * 4u;
                atlas_rgba_[idx + 0u] = flat_rgba[0];
                atlas_rgba_[idx + 1u] = flat_rgba[1];
                atlas_rgba_[idx + 2u] = flat_rgba[2];
                atlas_rgba_[idx + 3u] = flat_rgba[3];
                continue;
            }

            const bool near_glyph = y_near_glyph &&
                                    (lx_f + 1.0f >= icon_cx - glyph_bb_hx &&
                                     lx_f <= icon_cx + glyph_bb_hx);

            float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f, sum_a = 0.0f;
            for (int sy = 0; sy < kSsaaGrid; ++sy) {
                const float py = ly_f +
                                 (static_cast<float>(sy) + 0.5f) / static_cast<float>(kSsaaGrid);
                for (int sx = 0; sx < kSsaaGrid; ++sx) {
                    const float px = lx_f +
                                     (static_cast<float>(sx) + 0.5f) / static_cast<float>(kSsaaGrid);
                    float pr = 0.0f, pg = 0.0f, pb = 0.0f, pa = 0.0f;

                    // 1. Subtle 1px drop shadow
                    if (sd_round_box_4r(px - cx, py - (cy + 1.0f), hx, hy, rr, rr, rr, rr) <= 0.0f) {
                        blend_over(pr, pg, pb, pa, pal.badge_pill_shadow, 1.0f);
                    }
                    // 2. Charcoal pill fill + 1px border
                    const float d_pill = sd_round_box_4r(px - cx, py - cy, hx, hy, rr, rr, rr, rr);
                    if (d_pill <= 0.0f) {
                        blend_over(pr, pg, pb, pa, pal.badge_pill_bg, 1.0f);
                        if (d_pill >= -1.0f) {
                            blend_over(pr, pg, pb, pa, border_col, 1.0f);
                        }
                    }

                    // 3. Vector Switch button glyph (bbox early-out + inverted cutout on cap/circle)
                    if (near_glyph) {
                        const float gx = px - icon_cx;
                        const float gy = py - icon_cy;
                        if (wide_cap) {
                            if (std::fabs(gx) <= cap_hx && std::fabs(gy) <= cap_hy &&
                                sd_round_box_4r(gx, gy, cap_hx, cap_hy, 3.0f, 3.0f, 3.0f, 3.0f) <= 0.0f) {
                                float d_ch = 1.0f;
                                const float sc = 1.0f / 3.4f;
                                if (sp.glyph == GlyphShape::CapZL) {
                                    d_ch = std::min(sd_letter_Z((gx + 4.1f) * sc, gy * sc),
                                                    sd_letter_L((gx - 4.1f) * sc, gy * sc));
                                } else if (sp.glyph == GlyphShape::CapZR) {
                                    d_ch = std::min(sd_letter_Z((gx + 4.1f) * sc, gy * sc),
                                                    sd_letter_R((gx - 4.1f) * sc, gy * sc));
                                } else {
                                    d_ch = std::min(sd_letter_L((gx + 4.1f) * sc, gy * sc),
                                                    sd_letter_R((gx - 4.1f) * sc, gy * sc));
                                }
                                blend_over(pr, pg, pb, pa,
                                           (d_ch <= 0.0f) ? pal.badge_glyph_cutout : glyph_fg, 1.0f);
                            }
                        } else if (gx * gx + gy * gy <= icon_r_sq) {
                            const float nx = gx / 3.9f;
                            const float ny = gy / 3.9f;
                            float d_ch = 1.0f;
                            switch (sp.glyph) {
                            case GlyphShape::LetterL:         d_ch = sd_letter_L(nx, ny); break;
                            case GlyphShape::LetterR:         d_ch = sd_letter_R(nx, ny); break;
                            case GlyphShape::CircleA:         d_ch = sd_letter_A(nx, ny); break;
                            case GlyphShape::CircleB:         d_ch = sd_letter_B(nx, ny); break;
                            case GlyphShape::CircleX:         d_ch = sd_letter_X(nx, ny); break;
                            case GlyphShape::CircleY:         d_ch = sd_letter_Y(nx, ny); break;
                            case GlyphShape::CircleUpDown:    d_ch = sd_up_down_arrows(nx, ny); break;
                            case GlyphShape::CircleLeftRight: d_ch = sd_left_right_arrows(nx, ny); break;
                            case GlyphShape::CircleDpad:      d_ch = sd_dpad_cross(nx, ny); break;
                            default: break;
                            }
                            blend_over(pr, pg, pb, pa,
                                       (d_ch <= 0.0f) ? pal.badge_glyph_cutout : glyph_fg, 1.0f);
                        }
                    }

                    sum_r += pr * pa;
                    sum_g += pg * pa;
                    sum_b += pb * pa;
                    sum_a += pa;
                }
            }

            const float out_a = sum_a * inv_samples;
            if (out_a > 1e-4f) {
                const float inv_a = inv_samples / out_a;
                const std::size_t idx =
                    (static_cast<std::size_t>(ay) * static_cast<std::size_t>(kAtlasWidth) +
                     static_cast<std::size_t>(ax)) * 4u;
                atlas_rgba_[idx + 0u] = static_cast<std::uint8_t>(std::clamp(sum_r * inv_a * 255.0f + 0.5f, 0.0f, 255.0f));
                atlas_rgba_[idx + 1u] = static_cast<std::uint8_t>(std::clamp(sum_g * inv_a * 255.0f + 0.5f, 0.0f, 255.0f));
                atlas_rgba_[idx + 2u] = static_cast<std::uint8_t>(std::clamp(sum_b * inv_a * 255.0f + 0.5f, 0.0f, 255.0f));
                atlas_rgba_[idx + 3u] = static_cast<std::uint8_t>(std::clamp(out_a * 255.0f + 0.5f, 0.0f, 255.0f));
            }
        }
    }

    if (sp.label.empty() || !fonts_ || !fonts_->is_initialized()) return;

    struct PlacedChar {
        mv::MvFontRegistry::RasterGlyph g;
        float pen_x = 0.0f;
    };
    std::vector<PlacedChar> chars;
    chars.reserve(8u);
    float pen = 0.0f;
    int ink_min_y = 1000;
    int ink_max_y = -1000;
    bool have_ink = false;

    std::size_t si = 0u;
    while (si < sp.label.size()) {
        const std::uint32_t cp = next_utf8_cp(sp.label, si);
        if (cp == 0u) break;
        mv::MvFontRegistry::RasterGlyph rg{};
        if (!fonts_->rasterize_glyph("GameFont", cp, kLabelFontPx, false, false, rg)) continue;
        if (rg.width > 0 && rg.height > 0 && !rg.alpha.empty()) {
            const int top = -rg.bearing_y;
            const int bot = top + rg.height;
            ink_min_y = std::min(ink_min_y, top);
            ink_max_y = std::max(ink_max_y, bot);
            have_ink = true;
        }
        const float adv = rg.advance;
        chars.push_back(PlacedChar{std::move(rg), pen});
        pen += adv;
    }
    if (!have_ink || chars.empty()) return;

    const float icon_right = icon_cx + (wide_cap ? cap_hx : icon_r);
    const float text_start_x = icon_right + 3.0f;
    const float ink_mid = 0.5f * static_cast<float>(ink_min_y + ink_max_y);
    const float baseline_y = cy - ink_mid;

    for (const PlacedChar& pc : chars) {
        if (pc.g.width <= 0 || pc.g.height <= 0 || pc.g.alpha.empty()) continue;
        const int dst_x0 = static_cast<int>(std::lround(text_start_x + pc.pen_x)) + pc.g.bearing_x;
        const int dst_y0 = static_cast<int>(std::lround(baseline_y)) - pc.g.bearing_y;
        for (int gy = 0; gy < pc.g.height; ++gy) {
            const int ly = dst_y0 + gy;
            if (ly < 1 || ly >= 1 + slot.pill_h) continue;
            const int ay = slot.atlas_y + ly;
            for (int gx = 0; gx < pc.g.width; ++gx) {
                const int lx = dst_x0 + gx;
                if (lx < 1 || lx >= 1 + slot.pill_w) continue;
                const std::uint8_t cov_u8 =
                    pc.g.alpha[static_cast<std::size_t>(gy) * static_cast<std::size_t>(pc.g.width) +
                               static_cast<std::size_t>(gx)];
                if (cov_u8 == 0u) continue;
                const int ax = slot.atlas_x + lx;
                if (ay < 0 || ay >= kAtlasHeight || ax < 0 || ax >= kAtlasWidth) continue;
                const std::size_t idx =
                    (static_cast<std::size_t>(ay) * static_cast<std::size_t>(kAtlasWidth) +
                     static_cast<std::size_t>(ax)) * 4u;
                float dr = static_cast<float>(atlas_rgba_[idx + 0u]) / 255.0f;
                float dg = static_cast<float>(atlas_rgba_[idx + 1u]) / 255.0f;
                float db = static_cast<float>(atlas_rgba_[idx + 2u]) / 255.0f;
                float da = static_cast<float>(atlas_rgba_[idx + 3u]) / 255.0f;
                blend_over(dr, dg, db, da, glyph_fg, static_cast<float>(cov_u8) / 255.0f);
                atlas_rgba_[idx + 0u] = static_cast<std::uint8_t>(std::clamp(dr * 255.0f + 0.5f, 0.0f, 255.0f));
                atlas_rgba_[idx + 1u] = static_cast<std::uint8_t>(std::clamp(dg * 255.0f + 0.5f, 0.0f, 255.0f));
                atlas_rgba_[idx + 2u] = static_cast<std::uint8_t>(std::clamp(db * 255.0f + 0.5f, 0.0f, 255.0f));
                atlas_rgba_[idx + 3u] = static_cast<std::uint8_t>(std::clamp(da * 255.0f + 0.5f, 0.0f, 255.0f));
            }
        }
    }
}

} // namespace winter::app
