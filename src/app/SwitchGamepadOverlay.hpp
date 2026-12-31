#pragma once

#include "mv/MvCanvas2D.hpp"
#include "mv/MvTypes.hpp"
#include "ui/Theme.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace winter::app {

// Pure CPU/Canvas-atlas Switch native gamepad HUD overlay + soft D-pad focus frame.
// Zero Deko3D or libnx headers: compiles and runs identically in headless Linux `winter_proof`,
// host unit tests, and Nintendo Switch `WinterApp` (heap-allocated 512x256 RGBA8 4x4 SSAA SDF
// incremental append-only persistent atlas; zero .bss bloat, < 4096 B stack frames,
// zero bare Color4 literals, zero pasted masks).
class SwitchGamepadOverlay {
public:
    static constexpr mv::SurfaceId kOverlaySurfaceId = 0xFFFF'FFFF'FFFF'FFF0ULL;
    static constexpr int kAtlasWidth = 512;
    static constexpr int kAtlasHeight = 256;

    SwitchGamepadOverlay() {
        slot_index_.fill(-1);
        cached_pill_w_.fill(0.0f);
    }

    // Non-owning pointer to MV's FreeType font registry (`MvRuntime::font_registry()`).
    // Safe to pass nullptr (badges degrade cleanly to crisp vector button icons without text).
    void set_font_registry(const mv::MvFontRegistry* fonts) noexcept;

    // Resets transient per-frame HUD hold state (e.g. skill-tab switch hold).
    void reset() noexcept {
        last_had_skill_slot_ = false;
        last_badge_count_ = 0u;
        last_drew_focus_frame_ = false;
        last_candidate_hint_count_ = 0u;
    }

    // Appends contextual charcoal 4x4 SDF capsules harmonized with locked Phase 3A A1-A4 controls
    // across all 23 MvGameplayMode states, plus optional warm-gold D-pad focus frame + [A] badge,
    // and MathDrill/Dishwash closed-loop tier target indicator when `gauge_assist_tier > 0`.
    // NEVER paints opaque top-layer coverup masks over original tutorial artwork.
    void append_to_frame(const mv::MvUiInputState& ui, int focused_target_id,
                         const ui::ThemePalette& pal, mv::MvRenderFrame& frame,
                         int gauge_assist_tier = 0);

    [[nodiscard]] std::uint64_t dirty_gen() const noexcept { return atlas_dirty_gen_; }
    [[nodiscard]] std::size_t last_badge_count() const noexcept { return last_badge_count_; }
    [[nodiscard]] std::size_t cached_slot_count() const noexcept { return slots_.size(); }
    [[nodiscard]] bool atlas_had_overflow() const noexcept { return atlas_overflow_; }
    [[nodiscard]] bool last_drew_focus_frame() const noexcept { return last_drew_focus_frame_; }
    [[nodiscard]] std::size_t last_candidate_hint_count() const noexcept {
        return last_candidate_hint_count_;
    }

    // Pre-populates all BadgeKinds (normal + accented variants) into the persistent atlas for
    // deterministic capacity verification in tests; returns true iff zero slots overflowed.
    bool verify_all_badges_fit_atlas(const ui::ThemePalette& pal);

private:
    enum class BadgeKind : std::uint8_t {
        FocusA = 0,
        HubMenuB,
        HubMenkoX,
        SkillLR,
        SkillSelectY,
        SkillCastA,
        ConfirmA,
        PanelSelectA,
        PanelPageB,
        HSceneGaugeZR,
        HSceneLockZL,
        HSceneCumX,
        HSceneCancelB,
        HSceneFlipB,
        SleepScrollLR,
        SleepDragY,
        SleepStopB,
        MathTierUpDown,
        MathSubmitAB,
        DishTierUpDown,
        DishLockZLB,
        ManualHoldZR,
        CalligraphyHold,
        PullUpHold,
        PullUpExitB,
        CampRecipeLR,
        CampStartA,
        CampExitB,
        CampTimingA,
        MenkoCardLR,
        MenkoEndB,
        WaiterLaneLR,
        WaiterThrowA,
        WaiterReloadB,
        RingPegDpad,
        RingHoldA,
        ShootJumpDpad,
        ShootFireA,
        FishCancelB,
        FishPullZR,
        MenkoHitA,
        DiaryPageLR,
        DiarySecretY,
        DiaryRedrawB,
        CameraSnapA,
        CameraSlowZL,
        CameraExitB,
        LaptopOffB,
        SelectLR,
        SelectConfirmA,
        AdvanceB,
        Count,
    };

    static constexpr std::size_t kBadgeKindCount =
        static_cast<std::size_t>(BadgeKind::Count);

    struct BadgeSpec;
    [[nodiscard]] static BadgeSpec spec_of(BadgeKind kind) noexcept;

    struct AtlasSlot {
        BadgeKind kind = BadgeKind::FocusA;
        bool active_accent = false;
        int atlas_x = 0;
        int atlas_y = 0;
        int cell_w = 0;
        int cell_h = 0;
        int pill_w = 0;
        int pill_h = 0;
    };

    struct PlacedBadge {
        BadgeKind kind = BadgeKind::FocusA;
        bool active_accent = false;
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;
    };

    void reset_persistent_atlas(const ui::ThemePalette& pal, bool fonts_ready);
    [[nodiscard]] float measure_pill_width(BadgeKind kind);
    void ensure_atlas_for(const PlacedBadge* badges, std::size_t count,
                          const ui::ThemePalette& pal);
    void rasterize_badge_into_atlas(const AtlasSlot& slot, const ui::ThemePalette& pal);

    const mv::MvFontRegistry* fonts_ = nullptr;
    std::vector<std::uint8_t> atlas_rgba_;
    std::vector<AtlasSlot> slots_;
    std::array<std::int16_t, kBadgeKindCount * 2u> slot_index_{};
    std::array<float, kBadgeKindCount> cached_pill_w_{};
    int atlas_pen_x_ = 1;
    int atlas_pen_y_ = 1;
    int atlas_row_h_ = 0;
    bool atlas_overflow_ = false;
    bool cached_fonts_ready_ = false;
    std::uint64_t cached_palette_key_ = 0u;
    std::uint64_t atlas_dirty_gen_ = 0u;
    std::size_t last_badge_count_ = 0u;
    bool last_drew_focus_frame_ = false;
    std::size_t last_candidate_hint_count_ = 0u;
    bool last_had_skill_slot_ = false;
};

} // namespace winter::app
