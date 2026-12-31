// Comprehensive Phase 3B host test suite (`WinterAppTests`):
// - All 16 minigames / 23 MvGameplayMode SwitchInputFusion mechanics & locked A1-A4 sign-offs
// - 1-frame neutral hover-break anti-sticky-hover across PictureCallCommon reverse-ID jumps
// - SwitchUiSkin (39 PC prompts + 16 JP UI labels harmonized with A1-A4; 0 story-prose edits)
// - SwitchGamepadOverlay (0 bare colors, 0 Bitmap.snap contamination, tutorial/modal auto-hide)
// - WinterApp missing-data screen, ONX1 [PERF] vsync= logging, 720p<->1080p hot-swap,
//   real Map034 MathDrill / Map036 Dishwash / Map018 PictureDrag & 2,500-frame real-asset soak!

#include "app/SwitchGamepadOverlay.hpp"
#include "app/SwitchInputFusion.hpp"
#include "app/SwitchUiSkin.hpp"
#include "app/WinterApp.hpp"
#include "core/UsbTelemetry.hpp"
#include "mv/MvSceneExtractor.hpp"
#include "mv/MvSoftwareRenderer.hpp"
#include "ui/UiKit.hpp"

#include "quickjs.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace winter;
using namespace winter::app;
using namespace winter::mv;
namespace Btn = winter::ui::UiButton;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            ++g_failures;                                                                          \
            return;                                                                                \
        }                                                                                          \
    } while (0)

#define CHECK_MSG(cond, msg)                                                                       \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, #cond,             \
                         std::string(msg).c_str());                                                \
            ++g_failures;                                                                          \
            return;                                                                                \
        }                                                                                          \
    } while (0)

struct TempDir {
    fs::path path;
    explicit TempDir(const char* tag) {
        path = fs::temp_directory_path() / (std::string("winter_app_test_") + tag);
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

InputFusionContext make_ctx(const MvUiInputState& ui) {
    InputFusionContext ctx{};
    ctx.canvas_vp_logical = rhi::ViewportRect{0, 16, 1280, 688};
    ctx.is_map_scene = ui.is_map_scene;
    ctx.is_choice_or_menu = ui.is_choice_or_menu;
    ctx.is_message_busy = ui.is_message_busy;
    ctx.active_cursor_icon = ui.active_cursor_icon;
    ctx.ui_state = &ui;
    return ctx;
}

bool has_ev(const std::vector<MvInputEvent>& evs, MvInputEventKind kind, int code_or_btn = -1) {
    for (const auto& e : evs) {
        if (e.kind != kind) continue;
        if (code_or_btn < 0) return true;
        if ((kind == MvInputEventKind::KeyDown || kind == MvInputEventKind::KeyUp) &&
            e.key_code == code_or_btn) {
            return true;
        }
        if ((kind == MvInputEventKind::MouseDown || kind == MvInputEventKind::MouseUp) &&
            e.button == code_or_btn) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 1. SwitchUiSkin unit tests (A1-A4 harmonized PC prompts + 16 JP labels + 0 story edits)
// ---------------------------------------------------------------------------
void test_switch_ui_skin() {
    CHECK(SwitchUiSkin::rule_count() >= 50u);

    // 16 untranslated Japanese UI labels
    CHECK(SwitchUiSkin::transform_text("日付：") == "日期：");
    CHECK(SwitchUiSkin::transform_text("常時ダッシュ") == "自动奔跑");
    CHECK(SwitchUiSkin::transform_text("コマンド記憶") == "记忆指令");
    CHECK(SwitchUiSkin::transform_text("売却する") == "出售");
    CHECK(SwitchUiSkin::transform_text("やめる") == "退出");
    CHECK(SwitchUiSkin::transform_text("タイトルへ") == "返回标题");
    CHECK(SwitchUiSkin::transform_text("ゲーム終了") == "结束游戏");
    CHECK(SwitchUiSkin::transform_text("セーブ") == "保存");
    CHECK(SwitchUiSkin::transform_text("オプション") == "设置");
    CHECK(SwitchUiSkin::transform_text("ニューゲーム") == "开始游戏");
    CHECK(SwitchUiSkin::transform_text("コンティニュー") == "继续游戏");
    CHECK(SwitchUiSkin::transform_text("ギャラリー") == "画廊");
    CHECK(SwitchUiSkin::transform_text("用語辞典") == "照片图鉴");
    CHECK(SwitchUiSkin::transform_text("使う") == "使用");
    CHECK(SwitchUiSkin::transform_text("スキル習得") == "学习技能");
    CHECK(SwitchUiSkin::transform_text("%1 の%2を獲得！") == "获得了 %1 点%2！");
    CHECK(SwitchUiSkin::transform_text("現在の経験値") == "当前经验值");
    CHECK(SwitchUiSkin::transform_text("次のレベルまで") == "距下一级");
    CHECK(SwitchUiSkin::transform_text("レベル") == "等级");
    CHECK(SwitchUiSkin::transform_text("回復アイテム") == "回复道具");
    CHECK(SwitchUiSkin::transform_text("アチーブメント") == "成就");

    // PC prompt harmonization checks (A3: L/R wheel, ZR gauge, ZL lock, X cum; A4: no ZR on TimeSkip)
    {
        const std::string t_time = SwitchUiSkin::transform_text(
            "另外，点击画面右下角的\\c[14]快进至下个时间段\\c[0]，");
        CHECK(t_time.find("点击") == std::string::npos);
        CHECK(t_time.find("ZR") == std::string::npos);
        CHECK(t_time.find(NxIcon::kZR) == std::string::npos);
    }
    {
        const std::string t_wheel = SwitchUiSkin::transform_text(
            "这些操作通过上下滑动\n\\c[14]鼠标滚轮\\c[0]\n也同样可以做到。");
        CHECK(t_wheel.find("鼠标滚轮") == std::string::npos);
        CHECK(t_wheel.find(NxIcon::kL) != std::string::npos);
        CHECK(t_wheel.find(NxIcon::kR) != std::string::npos);
    }
    {
        const std::string t_h = SwitchUiSkin::transform_text(
            "\\>长按左键：\\c[14]体位加速\\c[0]\\<\n\\>放开左键：\\c[14]体位减速\\c[0]\\<\n\\>点击右键：\\c[14]锁定速度\\c[0]\\<\\^");
        CHECK(t_h.find("左键") == std::string::npos);
        CHECK(t_h.find("右键") == std::string::npos);
        CHECK(t_h.find(NxIcon::kZR) != std::string::npos);
        CHECK(t_h.find(NxIcon::kZL) != std::string::npos);
    }
    {
        const std::string t_cum = SwitchUiSkin::transform_text(
            "在做爱时想要\\c[14]「射精」\\c[0]的话，\n可以通过\\c[14]按下鼠标中键、确认键、\n维持最大加速阶段\\c[0]这几种方式做到。");
        CHECK(t_cum.find("鼠标中键") == std::string::npos);
        CHECK(t_cum.find("（") == std::string::npos);
        CHECK(t_cum.find(NxIcon::kX) != std::string::npos);
        // Standalone per-line code 401 transformation (Map026:E018p4[195..196]): zero unclosed `（`!
        const std::string line1 = SwitchUiSkin::transform_text("可以通过\\c[14]按下鼠标中键、确认键、");
        const std::string line2 = SwitchUiSkin::transform_text("维持最大加速阶段\\c[0]这几种方式做到。");
        CHECK(line1 == std::string("可以通过\\c[14]按下") + std::string(NxIcon::kX) + "键，或");
        CHECK(line1.find("（") == std::string::npos);
        CHECK(line2 == "维持最大加速阶段\\c[0]等方式做到。");
    }
    {
        // Map039 Camera tutorial exact-only PC verb rule (never alters story substrings)
        CHECK(SwitchUiSkin::transform_text("点击之后，") == "选择之后，");
        const std::string story_click = "她点击之后，笑了。";
        CHECK(SwitchUiSkin::transform_text(story_click) == story_click);
    }
    {
        const std::string t_help = SwitchUiSkin::transform_text(
            "\\c[14]当鼠标操作无效\\c[0]时使用，或许能有改善……");
        CHECK(t_help.find("鼠标") == std::string::npos);
        CHECK(t_help.find("操作无响应") != std::string::npos);
    }

    // Strict non-mutation of excluded story lines & caster-wheel shelf item!
    const std::string story1 = "他用力按住结衣的头，轻轻抚摸着。";
    const std::string story2 = "主动按住乳房……";
    const std::string story3 = "嗯……我会帮你按住的……";
    const std::string shelf = "下方带有滚轮可以推着走的很方便的架子。";
    CHECK(SwitchUiSkin::transform_text(story1) == story1);
    CHECK(SwitchUiSkin::transform_text(story2) == story2);
    CHECK(SwitchUiSkin::transform_text(story3) == story3);
    CHECK(SwitchUiSkin::transform_text(shelf) == shelf);

    std::printf("[TEST] SwitchUiSkin (A1-A4 harmonized + 16 JP labels + 0 story edits) OK\n");
}

// ---------------------------------------------------------------------------
// 2. SwitchInputFusion exhaustive unit tests across all 16 mechanics & A1-A4
// ---------------------------------------------------------------------------
void test_input_fusion_all_mechanics() {
    SwitchInputFusion fusion;
    std::vector<MvInputEvent> evs;
    const float dt = 1.0f / 60.0f;

    // 2a. Neutral 1-frame hover-break on cross-hotspot D-pad snap + delayed A click
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.targets.push_back(MvInteractiveTarget{25, {100.0f, 150.0f, 60.0f, 60.0f}, true, true});
        ui.targets.push_back(MvInteractiveTarget{21, {400.0f, 150.0f, 60.0f, 60.0f}, true, true});
        const auto ctx = make_ctx(ui);

        // First snap picks closest to center (430, 180 -> id 21)
        platform::InputFrame in{};
        in.buttons_down = Btn::Left;
        fusion.update(dt, in, ctx, evs);
        CHECK(fusion.focused_target_id() == 21);
        CHECK(!fusion.pointer_visible());

        // Snap Left to id 25 (cross-hotspot!) + simultaneously press A -> MUST emit MouseMove(0,0) first!
        in = {};
        in.buttons_down = Btn::Left | Btn::A;
        fusion.update(dt, in, ctx, evs);
        CHECK(fusion.focused_target_id() == 25);
        CHECK(!evs.empty() && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0)); // Delayed by 1 frame!

        // Next frame arrives at target 25 (130, 180) and fires click cleanly
        in = {};
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
    }

    // 2b. A4 LOCKED: Time-Skip Pic #70 has ZERO single-key shortcut!
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.targets.push_back(MvInteractiveTarget{70, {580.0f, 350.0f, 165.0f, 46.0f}, true, true});
        const auto ctx = make_ctx(ui);

        const std::uint64_t keys[] = {Btn::Minus, Btn::X, Btn::ZL, Btn::ZR, Btn::L, Btn::R};
        for (std::uint64_t b : keys) {
            platform::InputFrame in{};
            in.buttons_down = b;
            in.buttons_held = b;
            fusion.update(dt, in, ctx, evs);
            for (const auto& e : evs) {
                if (e.kind == MvInputEventKind::MouseDown && e.button == 0) {
                    CHECK_MSG(!(e.x >= 580.0f && e.y >= 350.0f),
                              "A4 violation: single-key shortcut clicked Time-Skip Pic #70!");
                }
            }
        }
    }

    // 2c. A3 LOCKED: tasukete chord (L + R + Minus held 30 frames -> Key 84 held 1 full tick!)
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.can_tasukete = true;
        const auto ctx = make_ctx(ui);

        platform::InputFrame in{};
        in.buttons_held = Btn::L | Btn::R | Btn::Minus;
        for (int f = 0; f < 29; ++f) {
            fusion.update(dt, in, ctx, evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 84));
        }
        // Frame 30: KeyDown(84) ONLY so MV Input.update() observes _currentState['tasukete']=true!
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 84));
        CHECK(!has_ev(evs, MvInputEventKind::KeyUp, 84));
        // Frame 31: balanced KeyUp(84), stays latched while chord remains held
        fusion.update(dt, in, ctx, evs);
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 84));
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 84));
        // Frame 32: silent until released
        fusion.update(dt, in, ctx, evs);
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 84));
        CHECK(!has_ev(evs, MvInputEventKind::KeyUp, 84));
    }

    // 2c2. NormalHub A confirm (is_event_running AND empty targets) holds KeyCode 13 for 1 full tick!
    for (int mode_case = 0; mode_case < 2; ++mode_case) {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 22;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.is_event_running = (mode_case == 0);
        const auto ctx = make_ctx(ui);

        platform::InputFrame in{};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));
        CHECK(!has_ev(evs, MvInputEventKind::KeyUp, 13));

        in = {};
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 13));
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
    }

    // 2d. A1 LOCKED: MathDrill closed-loop Up/Down (0->1->2->3) + arrival-latch submit + instant ZR yield
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 34;
        ui.gameplay_mode = MvGameplayMode::MathDrill;
        ui.gauge_bar_y = 350;
        ui.gauge_level = 0;

        // First Up from idle 0 selects Tier 1 (natural 0 -> 1 -> 2 -> 3) and holds MouseDown(0)
        platform::InputFrame in{};
        in.buttons_down = Btn::Up;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.gauge_assist_tier() == 1);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));

        // Second Up steps cleanly from Tier 1 -> Tier 2
        in = {};
        in.buttons_down = Btn::Up;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.gauge_assist_tier() == 2);

        // Press A while bar is still gliding (level 0 != 2) -> latches submit, does NOT fire early!
        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        // Bar reaches tier 2 (Y=260, level=2) for 2 stable frames -> fires Right-Click submit!
        ui.gauge_bar_y = 260;
        ui.gauge_level = 2;
        in = {};
        fusion.update(dt, in, make_ctx(ui), evs); // settle frame 1
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));
        fusion.update(dt, in, make_ctx(ui), evs); // settle frame 2 -> submit!
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));

        // Pressing ZR immediately yields closed-loop assist to seamless manual hold!
        in = {};
        in.buttons_down = Btn::ZR;
        in.buttons_held = Btn::ZR;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.gauge_assist_tier() == 0);
    }

    // 2e. A1 LOCKED: Dishwash closed-loop 0..3 + unlock-on-tier-change + ZL lock
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 36;
        ui.gameplay_mode = MvGameplayMode::Dishwash;
        ui.gauge_bar_y = 260;
        ui.gauge_level = 2;
        ui.is_gauge_locked = true;

        // Press Down while locked -> emits Right-Click to unlock AND targets Tier 1
        platform::InputFrame in{};
        in.buttons_down = Btn::Down;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.gauge_assist_tier() == 1);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));

        // Step Down again to Tier 0 (rest)
        ui.is_gauge_locked = false;
        in = {};
        in.buttons_down = Btn::Down;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.gauge_assist_tier() == 0);
    }

    // 2f. A2 LOCKED: ShootingGallery 2x5 target grid (non-bullseye offset) + 0.45x stick dampening
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 157;
        ui.gameplay_mode = MvGameplayMode::ShootingGallery;

        // D-pad Right jumps from idx 2 -> idx 3 (target 4 body [510..580, 100..200], bullseye [535..551, 143..155])
        platform::InputFrame in{};
        in.buttons_down = Btn::Right;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.shoot_grid_index() == 3);
        const float jx = fusion.pointer_x();
        const float jy = fusion.pointer_y();
        // Inside target body [510..580, 100..200], NOT auto-locked inside 14x10 bullseye [535..551, 143..155]!
        CHECK(jx >= 510.0f && jx <= 580.0f && jy >= 100.0f && jy <= 200.0f);
        CHECK(!(jx >= 535.0f && jx <= 551.0f && jy >= 143.0f && jy <= 155.0f));

        // Left stick inside target body moves at 0.45x precision speed!
        in = {};
        in.stick_lx = 1.0f;
        fusion.update(dt, in, make_ctx(ui), evs);
        const float dx_inside = fusion.pointer_x() - jx;
        const float expected_inside = SwitchInputFusion::kPointerSpeedPxPerSec *
                                      SwitchInputFusion::kShootTargetDampScale * dt;
        CHECK(std::fabs(dx_inside - expected_inside) < 0.05f);

        // Fire with ZR
        in = {};
        in.buttons_down = Btn::ZR;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
    }

    // 2g. A3 LOCKED: HSceneGauge ZR gauge / ZL lock / L,R wheel / X Cum strictly separate from A!
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::HSceneGauge;
        ui.can_switch_skill_tab = true;
        const auto ctx = make_ctx(ui);

        // A clicks skill -> MUST NOT emit KeyDown(13) Cum!
        platform::InputFrame in{};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));

        // X triggers Cum -> emits KeyDown(13) ('ok')!
        in = {};
        in.buttons_down = Btn::X;
        in.buttons_held = Btn::X;
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));

        // L/R emits Wheel(-120 / +120)
        in = {};
        in.buttons_down = Btn::R;
        fusion.update(dt, in, ctx, evs);
        bool saw_wheel_pos = false;
        for (const auto& e : evs) {
            if (e.kind == MvInputEventKind::Wheel && e.delta_y > 0.0f) saw_wheel_pos = true;
        }
        CHECK(saw_wheel_pos);
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 13));

        // ZL emits Right-Click lock
        in = {};
        in.buttons_down = Btn::ZL;
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));
    }

    // 2h. SleepDrag (Map018): L/R wheel + gamepad Y grab/drag + B stop
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 18;
        ui.gameplay_mode = MvGameplayMode::SleepDrag;
        ui.is_picture_drag_active = true;
        ui.drag_targets.push_back(MvDragTarget{61, {100.0f, 30.0f, 120.0f, 90.0f}, true, true, false});
        const auto ctx = make_ctx(ui);

        platform::InputFrame in{};
        in.buttons_down = Btn::L;
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::Wheel));

        in = {};
        in.buttons_down = Btn::Y;
        fusion.update(dt, in, ctx, evs);
        CHECK(fusion.is_gamepad_dragging());
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));

        const float px0 = fusion.pointer_x();
        in = {};
        in.stick_lx = 1.0f;
        fusion.update(dt, in, ctx, evs);
        CHECK(fusion.pointer_x() > px0 + 2.0f);

        in = {};
        in.buttons_down = Btn::Y;
        fusion.update(dt, in, ctx, evs);
        CHECK(!fusion.is_gamepad_dragging());
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
    }

    // 2i. WaiterServe 4 lanes, RingToss 3x3 hold>=24f, RightPanelPage1/2, Diary, Campfire, Menko
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 155;
        ui.gameplay_mode = MvGameplayMode::WaiterServe;
        platform::InputFrame in{};
        in.buttons_down = Btn::Right;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.waiter_lane() == 2);
        in = {};
        in.buttons_down = Btn::B;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2)); // Reload

        ui.map_id = 156;
        ui.gameplay_mode = MvGameplayMode::RingToss;
        in = {};
        in.buttons_down = Btn::Up;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.ring_peg_index() == 1);
        in = {};
        in.buttons_down = Btn::ZR;
        in.buttons_held = Btn::ZR;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        // Hold 26 frames without releasing -> no early MouseUp
        in.buttons_down = 0u;
        for (int f = 0; f < 26; ++f) {
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(!has_ev(evs, MvInputEventKind::MouseUp, 0));
        }
        in.buttons_held = 0u;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // RightPanelPage2 discrete 7-heroine + 4-icon grid
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::RightPanelPage2;
        in = {};
        in.buttons_down = Btn::Down;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.right_panel_index() == 1);
        CHECK(!fusion.pointer_visible());
    }

    // 2j. Map026 (Bath Skill-Holder tutorial) & Map039 (Camera tutorial) & Sw[1] hub_shortcuts_active:
    // L/R MUST emit Wheel ±120 ONLY when `can_switch_skill_tab` is true; B/Y emit Right-Click when
    // no skill slots exist; Plus stays Map010-only!
    for (int test_case = 0; test_case < 3; ++test_case) {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        if (test_case == 0) {
            ui.map_id = 26;
            ui.hub_shortcuts_active = true;
            ui.can_switch_skill_tab = true;
        } else if (test_case == 1) {
            ui.map_id = 39;
            ui.hub_shortcuts_active = true;
            ui.can_switch_skill_tab = true;
        } else {
            ui.map_id = 99;
            ui.hub_shortcuts_active = true;
            ui.can_switch_skill_tab = true;
        }
        const auto ctx = make_ctx(ui);

        platform::InputFrame in{};
        in.buttons_down = Btn::L;
        fusion.update(dt, in, ctx, evs);
        bool saw_neg = false;
        for (const auto& e : evs) {
            if (e.kind == MvInputEventKind::Wheel && e.delta_y < 0.0f) saw_neg = true;
        }
        CHECK(saw_neg);

        in = {};
        in.buttons_down = Btn::R;
        fusion.update(dt, in, ctx, evs);
        bool saw_pos = false;
        for (const auto& e : evs) {
            if (e.kind == MvInputEventKind::Wheel && e.delta_y > 0.0f) saw_pos = true;
        }
        CHECK(saw_pos);

        // B clears hover over 2f at (0,0) when mouse wasn't settled at (0,0) yet, then fires MouseDown(2)/MouseUp(2)!
        in = {};
        in.buttons_down = Btn::B;
        fusion.update(dt, in, ctx, evs);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));
        in = {};
        fusion.update(dt, in, ctx, evs); // hover settle tick 1
        CHECK(evs.empty());
        fusion.update(dt, in, ctx, evs); // hover settle tick 2 -> MouseDown(2) at (0,0)
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));
        fusion.update(dt, in, ctx, evs); // MouseUp(2)
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 2));

        // Second B while already unfocused & settled at (0,0) fires in 0-frame latency!
        in = {};
        in.buttons_down = Btn::B;
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 2));

        // Bug 3A fix: Y on empty skill tab when can_switch_skill_tab==true MUST NOT emit right-click!
        in = {};
        in.buttons_down = Btn::Y;
        fusion.update(dt, in, ctx, evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        // Plus MUST NOT trigger Map010 Pic #78 shortcut on Map026/Map039/other maps
        in = {};
        in.buttons_down = Btn::Plus;
        fusion.update(dt, in, ctx, evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
    }

    // 2k. AppletLifecycle raw stick Y negation (libnx +Y=up -> screen-space -1=up, +1=down)
    {
        platform::InputFrame in{};
        platform::AppletLifecycle::apply_raw_sticks(0, 32767, 0, -32767, in);
        CHECK(std::fabs(in.stick_lx) < 1e-5f);
        CHECK(std::fabs(in.stick_ly - (-1.0f)) < 1e-4f);
        CHECK(std::fabs(in.stick_rx) < 1e-5f);
        CHECK(std::fabs(in.stick_ry - 1.0f) < 1e-4f);

        platform::AppletLifecycle::apply_raw_sticks(-32767, -32767, 32767, 32767, in);
        CHECK(std::fabs(in.stick_lx - (-1.0f)) < 1e-4f);
        CHECK(std::fabs(in.stick_ly - 1.0f) < 1e-4f);
        CHECK(std::fabs(in.stick_rx - 1.0f) < 1e-4f);
        CHECK(std::fabs(in.stick_ry - (-1.0f)) < 1e-4f);

        // Inside deadzone snaps cleanly to 0.0f
        platform::AppletLifecycle::apply_raw_sticks(2000, 2000, -2000, -2000, in);
        CHECK(in.stick_lx == 0.0f && in.stick_ly == 0.0f &&
              in.stick_rx == 0.0f && in.stick_ry == 0.0f);
    }

    // 2l. NormalHub selector unlock (#71 P0-3c): Sw[7] (`is_picture_input_disabled`) MUST NOT lock
    // D-pad, stick, A click, or B right-click cancel when `is_parallel_selector_active` or targets exist!
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.is_picture_input_disabled = true;
        ui.is_parallel_selector_active = true;
        ui.targets.push_back(MvInteractiveTarget{-101, {120.0f, 100.0f, 80.0f, 60.0f}, true, true});
        ui.targets.push_back(MvInteractiveTarget{-102, {420.0f, 100.0f, 80.0f, 60.0f}, true, true});
        const auto ctx = make_ctx(ui);

        platform::InputFrame in{};
        in.buttons_down = Btn::Right;
        fusion.update(dt, in, ctx, evs);
        CHECK(fusion.focused_target_id() != 0);

        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));

        in = {};
        in.buttons_down = Btn::B;
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));

        // Left stick pointer works too
        in = {};
        in.stick_lx = 1.0f;
        fusion.update(dt, in, ctx, evs);
        CHECK(fusion.pointer_visible());

        // True cutscene lock (`is_picture_input_disabled && !is_parallel_selector_active && targets.empty`)
        // still hides pointer and maps A -> 1-frame held KeyCode 13.
        ui.is_parallel_selector_active = false;
        ui.targets.clear();
        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(!fusion.pointer_visible());
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));
        CHECK(!has_ev(evs, MvInputEventKind::KeyUp, 13));
    }

    // 2m. Var[39]/Var[40] event-order & 2-frame EV008 code-119 cadence fix (#71 P0-4 / #152):
    // CampfireSelect & CharacterSelect hover 1 full MV tick with zero redundant MouseMove before
    // MouseDown(0); RightPanelGrid hovers 2 full MV ticks on move frame; interrupting phase 3
    // balances MouseUp(0)!
    {
        auto check_hovered_click = [&](MvGameplayMode mode, int map_id, std::uint64_t btn,
                                       float expect_x, float expect_y) {
            fusion.reset();
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = map_id;
            ui.gameplay_mode = mode;
            const auto ctx = make_ctx(ui);

            platform::InputFrame in{};
            in.buttons_down = btn;
            fusion.update(dt, in, ctx, evs);
            CHECK(has_ev(evs, MvInputEventKind::MouseMove));
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0)); // Hover frame 0 (writer updates Var[39]/40)

            in = {};
            fusion.update(dt, in, ctx, evs);
            CHECK(!has_ev(evs, MvInputEventKind::MouseMove)); // Zero redundant MouseMove in phase 1
            CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
            bool matched_xy = false;
            for (const auto& e : evs) {
                if (e.kind == MvInputEventKind::MouseDown && e.button == 0 &&
                    std::fabs(e.x - expect_x) < 1.0f && std::fabs(e.y - expect_y) < 1.0f) {
                    matched_xy = true;
                }
            }
            CHECK(matched_xy);
            CHECK(!has_ev(evs, MvInputEventKind::MouseUp, 0));

            fusion.update(dt, in, ctx, evs);
            CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
        };

        check_hovered_click(MvGameplayMode::CampfireSelect, 114, Btn::Left, 161.0f, 240.0f);
        check_hovered_click(MvGameplayMode::CampfireSelect, 114, Btn::Right, 360.0f, 240.0f);
        check_hovered_click(MvGameplayMode::CampfireSelect, 114, Btn::A, 260.0f, 200.0f);
        check_hovered_click(MvGameplayMode::CharacterSelect, 9, Btn::Left, 337.0f, 212.0f);
        check_hovered_click(MvGameplayMode::CharacterSelect, 53, Btn::Right, 622.0f, 212.0f);
        check_hovered_click(MvGameplayMode::CharacterSelect, 9, Btn::A, 490.0f, 170.0f);

        // RightPanelGrid: moving + pressing A on same frame hovers 2 full ticks (EV009 + 2f EV008);
        // zero redundant MouseMove in phase 1; interrupting phase 3 emits MouseUp(0) cleanly!
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::RightPanelPage1;
        const auto ctx = make_ctx(ui);

        platform::InputFrame in{};
        in.buttons_down = Btn::Down | Btn::A;
        fusion.update(dt, in, ctx, evs);
        CHECK(fusion.right_panel_index() == 1);
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0)); // Deferred past EV009/EV008!
        in = {};
        fusion.update(dt, in, ctx, evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseMove)); // Zero redundant MouseMove!
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
        fusion.update(dt, in, ctx, evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        // Interrupting on phase 3 with Down|A MUST emit MouseUp(0) cleanly
        in = {};
        in.buttons_down = Btn::Down | Btn::A;
        fusion.update(dt, in, ctx, evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
    }

    // 2n. Fast single-frame capacitive `touch_tapped` in Menus AND ALL 12 direct_drag modes +
    // touch interrupt clearing SleepDrag gamepad drag + simultaneous Joy-Con buttons (#71 P0-5)
    {
        // Menus: touch_tapped emits TouchStart + TouchEnd
        fusion.reset();
        MvUiInputState menu_ui{};
        menu_ui.is_map_scene = false;
        menu_ui.is_choice_or_menu = true;
        platform::InputFrame tap{};
        tap.touch_tapped = true;
        tap.touch_x = 640.0f;
        tap.touch_y = 360.0f;
        fusion.update(dt, tap, make_ctx(menu_ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::TouchStart));
        CHECK(has_ev(evs, MvInputEventKind::TouchEnd));

        // All 12 direct_drag modes respond cleanly to single-frame `touch_tapped`
        const MvGameplayMode direct_modes[12] = {
            MvGameplayMode::Calligraphy,    MvGameplayMode::MathDrill,
            MvGameplayMode::Dishwash,       MvGameplayMode::PullUp,
            MvGameplayMode::CampfireCook,   MvGameplayMode::WaiterServe,
            MvGameplayMode::RingToss,       MvGameplayMode::ShootingGallery,
            MvGameplayMode::FishingHit,     MvGameplayMode::MenkoBattle,
            MvGameplayMode::SleepDrag,      MvGameplayMode::HSceneGauge,
        };
        for (MvGameplayMode dm : direct_modes) {
            fusion.reset();
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = dm;
            platform::InputFrame in{};
            in.touch_tapped = true;
            in.touch_x = 960.0f; // Right half of 1280x720 screen
            in.touch_y = 500.0f; // Lower half of 1280x720 screen
            fusion.update(dt, in, make_ctx(ui), evs);
            if (dm == MvGameplayMode::SleepDrag || dm == MvGameplayMode::HSceneGauge) {
                // Non-drag tap uses synthetic click (hover then MouseDown)
                CHECK(has_ev(evs, MvInputEventKind::MouseMove));
                bool saw_down = false;
                for (int f = 0; f < 4; ++f) {
                    platform::InputFrame idle{};
                    fusion.update(dt, idle, make_ctx(ui), evs);
                    if (has_ev(evs, MvInputEventKind::MouseDown, 0)) saw_down = true;
                }
                CHECK(saw_down);
            } else {
                CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
                CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
            }
        }

        // Touch interrupts SleepDrag gamepad Y-toggle drag cleanly
        fusion.reset();
        MvUiInputState sleep_ui{};
        sleep_ui.is_map_scene = true;
        sleep_ui.map_id = 18;
        sleep_ui.gameplay_mode = MvGameplayMode::SleepDrag;
        sleep_ui.is_picture_drag_active = true;
        sleep_ui.drag_targets.push_back(MvDragTarget{61, {100.0f, 30.0f, 120.0f, 90.0f}, true, true, false});
        platform::InputFrame in{};
        in.buttons_down = Btn::Y;
        fusion.update(dt, in, make_ctx(sleep_ui), evs);
        CHECK(fusion.is_gamepad_dragging());
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 640.0f;
        in.touch_y = 360.0f;
        fusion.update(dt, in, make_ctx(sleep_ui), evs);
        CHECK(!fusion.is_gamepad_dragging());
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));

        // Simultaneous Joy-Con buttons while holding touch: MathDrill A submit, HSceneGauge X/ZL/L/R, FishingHit B
        fusion.reset();
        MvUiInputState math_ui{};
        math_ui.is_map_scene = true;
        math_ui.map_id = 34;
        math_ui.gameplay_mode = MvGameplayMode::MathDrill;
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 640.0f;
        in.touch_y = 360.0f;
        fusion.update(dt, in, make_ctx(math_ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        in = {};
        in.touch_down = true;
        in.touch_x = 640.0f;
        in.touch_y = 360.0f;
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(math_ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));
        CHECK(!has_ev(evs, MvInputEventKind::MouseUp, 0)); // Touch hold stays unbroken!

        fusion.reset();
        MvUiInputState hs_ui{};
        hs_ui.is_map_scene = true;
        hs_ui.map_id = 10;
        hs_ui.gameplay_mode = MvGameplayMode::HSceneGauge;
        hs_ui.can_switch_skill_tab = true;
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 640.0f;
        in.touch_y = 360.0f;
        in.buttons_down = Btn::X | Btn::L | Btn::ZL;
        in.buttons_held = Btn::X;
        fusion.update(dt, in, make_ctx(hs_ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));
        CHECK(has_ev(evs, MvInputEventKind::Wheel));
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));

        fusion.reset();
        MvUiInputState fish_ui{};
        fish_ui.is_map_scene = true;
        fish_ui.map_id = 10;
        fish_ui.gameplay_mode = MvGameplayMode::FishingHit;
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 640.0f;
        in.touch_y = 360.0f;
        in.buttons_down = Btn::B;
        fusion.update(dt, in, make_ctx(fish_ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));
    }

    // 2o. SleepDrag auto-clear when active_dt vanishes (#71 P1-3)
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 18;
        ui.gameplay_mode = MvGameplayMode::SleepDrag;
        ui.is_picture_drag_active = true;
        ui.drag_targets.push_back(MvDragTarget{61, {100.0f, 30.0f, 120.0f, 90.0f}, true, true, false});
        ui.targets.push_back(MvInteractiveTarget{25, {300.0f, 140.0f, 60.0f, 60.0f}, true, true});

        platform::InputFrame in{};
        in.buttons_down = Btn::Y;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.is_gamepad_dragging());

        // Game erases Pic #61 -> auto-clears drag + emits MouseUp(0) + D-pad works same frame!
        ui.drag_targets.clear();
        ui.is_picture_drag_active = false;
        in = {};
        in.buttons_down = Btn::Right;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(!fusion.is_gamepad_dragging());
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
        CHECK(fusion.focused_target_id() == 25);
    }

    // 2p. Left-stick fallback in DiaryScreen/MenkoMaint/LaptopApp + first-A target snap parity (#71 P1-5)
    {
        for (MvGameplayMode m : {MvGameplayMode::DiaryScreen, MvGameplayMode::MenkoMaint,
                                 MvGameplayMode::LaptopApp}) {
            fusion.reset();
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 4;
            ui.gameplay_mode = m;
            const float x0 = fusion.pointer_x();
            platform::InputFrame in{};
            in.stick_lx = 1.0f;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(fusion.pointer_visible());
            CHECK(fusion.pointer_x() > x0 + 1.0f);
            CHECK(has_ev(evs, MvInputEventKind::MouseMove));
        }

        for (MvGameplayMode m : {MvGameplayMode::MenkoMaint, MvGameplayMode::LaptopApp,
                                 MvGameplayMode::SleepDrag, MvGameplayMode::HSceneGauge}) {
            fusion.reset();
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = m;
            ui.targets.push_back(MvInteractiveTarget{42, {80.0f, 90.0f, 40.0f, 40.0f}, true, true});
            platform::InputFrame in{};
            in.buttons_down = Btn::A;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(fusion.focused_target_id() == 42);
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0)); // Snaps first instead of blind-clicking!
        }
    }

    // 2q. Focus-loss transient flush (#68 P1)
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 18;
        ui.gameplay_mode = MvGameplayMode::SleepDrag;
        platform::InputFrame in{};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 640.0f;
        in.touch_y = 360.0f;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));

        evs.clear();
        fusion.flush_transient_inputs(evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
        // Idempotent second flush emits nothing
        evs.clear();
        fusion.flush_transient_inputs(evs);
        CHECK(evs.empty());

        // Flush mid-menu-touch emits TouchEnd
        MvUiInputState menu_ui{};
        menu_ui.is_map_scene = false;
        menu_ui.is_choice_or_menu = true;
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 640.0f;
        in.touch_y = 360.0f;
        fusion.update(dt, in, make_ctx(menu_ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::TouchStart));
        evs.clear();
        fusion.flush_transient_inputs(evs);
        CHECK(has_ev(evs, MvInputEventKind::TouchEnd));
    }

    // 2r. Bug 2 (#81/#84): Sw[78] Position Swap blue silhouette residuals
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 26;
        ui.gameplay_mode = MvGameplayMode::HSceneGauge;
        ui.is_picture_input_disabled = true; // Sw[7]=ON
        ui.is_position_swap = true;          // Sw[78]=ON
        ui.can_switch_skill_tab = false;
        // Map026 EV024 pos 43 (Miyuki's current spot) & pos 44 (bath floor target)
        ui.targets.push_back(MvInteractiveTarget{-101, {415.0f, 238.0f, 75.0f, 62.0f}, true, true});
        ui.targets.push_back(MvInteractiveTarget{-102, {336.0f, 276.0f, 99.0f, 71.0f}, true, true});

        // Move pointer inside pos 43 (452, 269) via stick, then clear snapped_target_id_ (0)
        // as happens right after clicking Miyuki to enter Sw[78].
        platform::InputFrame in{};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 452.0f * (1280.0f / 745.0f);
        in.touch_y = 16.0f + 269.0f * (688.0f / 400.0f);
        fusion.update(dt, in, make_ctx(ui), evs);
        // Touch-down in Sw[78] MUST preview MouseMove ONLY (NO MouseDown(0) yet)!
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // Dragging finger to pos 44 still previews MouseMove ONLY
        in = {};
        in.touch_down = true;
        in.touch_x = 385.0f * (1280.0f / 745.0f);
        in.touch_y = 16.0f + 311.0f * (688.0f / 400.0f);
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // Releasing finger confirms swap at release point!
        in = {};
        in.touch_just_released = true;
        in.touch_x = 385.0f * (1280.0f / 745.0f);
        in.touch_y = 16.0f + 311.0f * (688.0f / 400.0f);
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // Now place pointer inside pos 43 via touch-down+cancel, then test FIRST D-pad Left press:
        // MUST skip pos 43 (containment inference) and snap directly to pos 44 (-102) with
        // ZERO MouseMove(0,0) neutral-break flicker!
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 452.0f * (1280.0f / 745.0f);
        in.touch_y = 16.0f + 269.0f * (688.0f / 400.0f);
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 0);

        in = {};
        in.buttons_down = Btn::Left;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -102);
        bool saw_origin_flicker = false;
        bool saw_pos44_move = false;
        for (const auto& e : evs) {
            if (e.kind == MvInputEventKind::MouseMove) {
                if (e.x == 0.0f && e.y == 0.0f) saw_origin_flicker = true;
                if (std::fabs(e.x - 385.5f) < 1.0f && std::fabs(e.y - 311.5f) < 1.0f) {
                    saw_pos44_move = true;
                }
            }
        }
        CHECK(!saw_origin_flicker);
        CHECK(saw_pos44_move);

        // ZR / X / L / R / ZL MUST be blocked during Sw[78], while B right-click cancel still works!
        in = {};
        in.buttons_down = Btn::ZR | Btn::X | Btn::L | Btn::R | Btn::ZL;
        in.buttons_held = Btn::ZR | Btn::X;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
        CHECK(!has_ev(evs, MvInputEventKind::Wheel));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        in = {};
        in.buttons_down = Btn::B;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));
    }

    // 2s. Bug 3 (#81/#84): Ergonomic skill UX (Y cycle -10..-14, L/R gated on can_switch_skill_tab
    //     + slot-1 re-snap, Sw[25] rising-edge auto-snap to heroine #20..25 / #31..34)
    {
        // NormalHub: Y cycles -10 -> -11 -> -12 -> -10; L/R blocked when !can_switch_skill_tab;
        // L/R re-snaps pointer to slot 1 (195, 378) when switching tab while focused on -12!
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.hub_shortcuts_active = true;
        ui.can_switch_skill_tab = false;
        ui.targets.push_back(MvInteractiveTarget{-12, {245.0f, 363.0f, 32.0f, 31.0f}, true, true});
        ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 31.0f}, true, true});
        ui.targets.push_back(MvInteractiveTarget{-11, {212.0f, 363.0f, 32.0f, 31.0f}, true, true});
        ui.targets.push_back(MvInteractiveTarget{22, {340.0f, 120.0f, 80.0f, 160.0f}, true, true});

        // L/R emits NO Wheel when can_switch_skill_tab == false (e.g. Sw[359]=ON)
        platform::InputFrame in{};
        in.buttons_down = Btn::R;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::Wheel));

        // Y focuses -10, then -11, then -12, then wraps to -10 (sorted left-to-right!)
        in = {};
        in.buttons_down = Btn::Y;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -10);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2)); // Y selects skill instead of right-clicking

        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -11);

        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -12);

        // Enable can_switch_skill_tab -> R emits Wheel(+120) AND re-snaps to slot 1 (-10, 195, 378)!
        ui.can_switch_skill_tab = true;
        in = {};
        in.buttons_down = Btn::R;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::Wheel));
        CHECK(fusion.focused_target_id() == -10);
        CHECK(std::fabs(fusion.pointer_x() - 195.0f) < 1.0f &&
              std::fabs(fusion.pointer_y() - 378.0f) < 1.0f);

        // Sw[25] rising edge (`is_skill_following` false -> true): auto-snaps to heroine Pic #22!
        ui.is_skill_following = true;
        ui.can_switch_skill_tab = false;
        ui.targets.clear();
        ui.targets.push_back(MvInteractiveTarget{22, {340.0f, 120.0f, 80.0f, 160.0f}, true, true});
        in = {};
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 22);

        // HSceneGauge: Y cycles skills, L/R gated on can_switch_skill_tab, Sw[25] prefers #31..34!
        fusion.reset();
        MvUiInputState hs{};
        hs.is_map_scene = true;
        hs.map_id = 10;
        hs.gameplay_mode = MvGameplayMode::HSceneGauge;
        hs.can_switch_skill_tab = false;
        hs.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 31.0f}, true, true});
        hs.targets.push_back(MvInteractiveTarget{22, {200.0f, 120.0f, 80.0f, 160.0f}, true, true});
        hs.targets.push_back(MvInteractiveTarget{32, {420.0f, 120.0f, 80.0f, 160.0f}, true, true});

        in = {};
        in.buttons_down = Btn::L;
        fusion.update(dt, in, make_ctx(hs), evs);
        CHECK(!has_ev(evs, MvInputEventKind::Wheel));

        in = {};
        in.buttons_down = Btn::Y;
        fusion.update(dt, in, make_ctx(hs), evs);
        CHECK(fusion.focused_target_id() == -10);

        hs.is_skill_following = true;
        in = {};
        fusion.update(dt, in, make_ctx(hs), evs);
        CHECK(fusion.focused_target_id() == 32); // Prefers [31..34] over [20..25] in HSceneGauge!
    }

    // 2t. Bonus Map039 CameraAim D-pad target snap alongside Left Stick + ZL slow aim
    {
        fusion.reset();
        MvUiInputState cam{};
        cam.is_map_scene = true;
        cam.map_id = 39;
        cam.gameplay_mode = MvGameplayMode::CameraAim;
        cam.targets.push_back(MvInteractiveTarget{20, {120.0f, 140.0f, 70.0f, 120.0f}, true, true});
        cam.targets.push_back(MvInteractiveTarget{22, {480.0f, 140.0f, 70.0f, 120.0f}, true, true});

        platform::InputFrame in{};
        in.buttons_down = Btn::Right;
        fusion.update(dt, in, make_ctx(cam), evs);
        CHECK(fusion.focused_target_id() == 22);

        in = {};
        in.buttons_down = Btn::Left;
        fusion.update(dt, in, make_ctx(cam), evs);
        CHECK(fusion.focused_target_id() == 20);
    }

    // 2u. HSceneGauge 1-press A couple entry, D-pad active_couple priority & focus/Sw[25] preservation
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 26;
        ui.gameplay_mode = MvGameplayMode::HSceneGauge;
        ui.active_couple_target_id = 31;
        MvInteractiveTarget clothes{12, {40.0f, 300.0f, 50.0f, 50.0f}, true, true};
        MvInteractiveTarget couple{31, {320.0f, 120.0f, 140.0f, 180.0f}, true, true};
        couple.has_custom_click = true;
        couple.click_x = 362.0f; // Distinct from rect center (390, 210)
        couple.click_y = 228.0f;
        ui.targets.push_back(clothes);
        ui.targets.push_back(couple);

        // Unfocused A press -> 1-press synthetic click on active_couple at custom (click_x, click_y)
        platform::InputFrame in{};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 31);
        CHECK(!fusion.pointer_visible());
        CHECK(std::fabs(fusion.pointer_x() - 362.0f) < 0.5f);
        CHECK(std::fabs(fusion.pointer_y() - 228.0f) < 0.5f);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0)); // Hover settle first!
        bool saw_down_at_custom = false;
        bool saw_up = false;
        for (int f = 0; f < 6; ++f) {
            platform::InputFrame idle{};
            fusion.update(dt, idle, make_ctx(ui), evs);
            for (const auto& e : evs) {
                if (e.kind == MvInputEventKind::MouseDown && e.button == 0 &&
                    std::fabs(e.x - 362.0f) < 0.5f && std::fabs(e.y - 228.0f) < 0.5f) {
                    saw_down_at_custom = true;
                }
                if (e.kind == MvInputEventKind::MouseUp && e.button == 0) {
                    saw_up = true;
                }
            }
        }
        CHECK(saw_down_at_custom);
        CHECK(saw_up);

        // Unfocused D-pad press -> prioritizes active_couple even when pointer sits inside clothes (id 12)
        fusion.reset();
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 65.0f * (1280.0f / 745.0f);
        in.touch_y = 16.0f + 325.0f * (688.0f / 400.0f);
        fusion.update(dt, in, make_ctx(ui), evs);
        in = {};
        in.touch_just_released = true;
        in.touch_x = 65.0f * (1280.0f / 745.0f);
        in.touch_y = 16.0f + 325.0f * (688.0f / 400.0f);
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 0 && !fusion.pointer_visible());

        in = {};
        in.buttons_down = Btn::Up;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 31);
        CHECK(std::fabs(fusion.pointer_x() - 362.0f) < 0.5f);
        CHECK(std::fabs(fusion.pointer_y() - 228.0f) < 0.5f);

        // Once focused on couple (31), D-pad Left navigates spatially to clothes (12)
        in = {};
        in.buttons_down = Btn::Left;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 12);

        // Already focused on clothes (12) -> pressing A clicks clothes (12) instead of active_couple!
        // First settle 1-frame neutral hover-break from 31 -> 12
        in = {};
        fusion.update(dt, in, make_ctx(ui), evs);
        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 12);
        bool clicked_clothes = false;
        for (const auto& e : evs) {
            if (e.kind == MvInputEventKind::MouseDown && e.button == 0 &&
                std::fabs(e.x - 65.0f) < 1.0f && std::fabs(e.y - 325.0f) < 1.0f) {
                clicked_clothes = true;
            }
        }
        CHECK(clicked_clothes);

        // Left-stick visible pointer -> pressing A clicks pointer directly (no hijack to couple)
        in = {};
        in.stick_lx = 1.0f;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.pointer_visible() && fusion.focused_target_id() == 0);
        const float px_stick = fusion.pointer_x();
        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 0);
        bool clicked_stick = false;
        for (const auto& e : evs) {
            if (e.kind == MvInputEventKind::MouseDown && e.button == 0 &&
                std::fabs(e.x - px_stick) < 1.0f) {
                clicked_stick = true;
            }
        }
        CHECK(clicked_stick);

        // Sw[25] skill-following steady-state & unfocused -> preserves existing first-A snap behavior
        fusion.reset();
        ui.is_skill_following = true;
        // Prime steady-state Sw[25] (rising edge auto-snaps to heroine 31 at custom click_x/y!)
        in = {};
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 31);
        CHECK(std::fabs(fusion.pointer_x() - 362.0f) < 0.5f);
        // Clear focus via touch-cancel so we are unfocused while Sw[25] stays active
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 10.0f;
        in.touch_y = 16.0f + 10.0f;
        fusion.update(dt, in, make_ctx(ui), evs);
        in = {};
        in.touch_just_released = true;
        in.touch_x = 10.0f;
        in.touch_y = 16.0f + 10.0f;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 0 && !fusion.pointer_visible());
        // Pressing A while unfocused in Sw[25] snaps to targets.front() (12), no active_couple hijack
        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 12);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // #117 P1 regression (a): rapid 2-frame A double-tap in HSceneGauge + Sw[78] rising edge
        // MUST NOT emit premature MouseDown on Frame 1 or stray MouseDown after Sw[78] entry,
        // and MUST cleanly auto-snap to the first destination spot (-100)!
        fusion.reset();
        ui.is_skill_following = false;
        ui.is_position_swap = false;
        ui.is_picture_input_disabled = false;
        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 31);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // Frame 1: rapid duplicate A press while pending_click_ is still settling -> ignored!
        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // Frame 2: Sw[78] turns ON while pending_click_ is STILL in-flight -> aborted cleanly,
        // 0 stray MouseDown emitted, and auto-snaps straight to Spot 44 (-100)!
        MvUiInputState swap_ui{};
        swap_ui.is_map_scene = true;
        swap_ui.map_id = 26;
        swap_ui.gameplay_mode = MvGameplayMode::HSceneGauge;
        swap_ui.is_position_swap = true;
        swap_ui.is_picture_input_disabled = true;
        swap_ui.targets.push_back(MvInteractiveTarget{-100, {336.0f, 276.0f, 99.0f, 71.0f}, true, true});
        in = {};
        fusion.update(dt, in, make_ctx(swap_ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(fusion.focused_target_id() == -100);
        for (int f = 0; f < 5; ++f) {
            fusion.update(dt, in, make_ctx(swap_ui), evs);
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
        }

        // #117 P1 regression (b): D-pad / Y / B / Left Stick redirect during Frames 1..3 of an
        // in-flight couple pending_click_ MUST abort the synthetic click cleanly!
        ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 31.0f}, true, true});
        for (int redirect_case = 0; redirect_case < 4; ++redirect_case) {
            fusion.reset();
            in = {};
            in.buttons_down = Btn::A;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(fusion.focused_target_id() == 31);
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

            platform::InputFrame redir{};
            if (redirect_case == 0) redir.buttons_down = Btn::Left;      // D-pad redirect
            else if (redirect_case == 1) redir.buttons_down = Btn::Y;    // Y skill cycle
            else if (redirect_case == 2) redir.buttons_down = Btn::B;    // B right-click cancel
            else redir.stick_lx = 1.0f;                                  // Left stick redirect
            fusion.update(dt, redir, make_ctx(ui), evs);
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

            // Subsequent idle frames must emit ZERO MouseDown(0) from the aborted couple click!
            platform::InputFrame idle{};
            for (int f = 0; f < 6; ++f) {
                fusion.update(dt, idle, make_ctx(ui), evs);
                CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
            }
        }
    }

    // 2v. Sw[78] rising-edge auto-snap (deferred empty-target retry + 0 origin flicker + stick priority + falling clear)
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 26;
        ui.gameplay_mode = MvGameplayMode::HSceneGauge;
        ui.is_position_swap = false;
        platform::InputFrame idle{};
        fusion.update(dt, idle, make_ctx(ui), evs);

        // Rising edge on frame where targets are not yet populated -> keeps auto-snap armed!
        ui.is_position_swap = true;
        ui.is_picture_input_disabled = true;
        fusion.update(dt, idle, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 0);

        // Next frame: spots arrive -> immediately auto-snaps to nearest (id -100) with 0 MouseMove(0,0)!
        ui.targets.push_back(MvInteractiveTarget{-100, {336.0f, 276.0f, 99.0f, 71.0f}, true, true});
        ui.targets.push_back(MvInteractiveTarget{-101, {80.0f, 100.0f, 60.0f, 60.0f}, true, true});
        fusion.update(dt, idle, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -100);
        bool saw_origin = false;
        bool saw_spot_move = false;
        for (const auto& e : evs) {
            if (e.kind == MvInputEventKind::MouseMove) {
                if (e.x == 0.0f && e.y == 0.0f) saw_origin = true;
                if (std::fabs(e.x - 385.5f) < 1.0f && std::fabs(e.y - 311.5f) < 1.0f) {
                    saw_spot_move = true;
                }
            }
        }
        CHECK(!saw_origin);
        CHECK(saw_spot_move);

        // Falling edge clears focus cleanly
        ui.is_position_swap = false;
        ui.is_picture_input_disabled = false;
        ui.targets.clear();
        fusion.update(dt, idle, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 0);

        // Rising edge while left stick moves -> stick takes priority over auto-snap
        ui.is_position_swap = true;
        ui.is_picture_input_disabled = true;
        ui.targets.push_back(MvInteractiveTarget{-100, {336.0f, 276.0f, 99.0f, 71.0f}, true, true});
        platform::InputFrame stick{};
        stick.stick_lx = 1.0f;
        fusion.update(dt, stick, make_ctx(ui), evs);
        CHECK(fusion.pointer_visible());
        CHECK(fusion.focused_target_id() == 0);
    }

    // 2w. Map010 Sw[1636] Call Heroine parity: rising-edge auto-snap, modal-cancel re-snap,
    //     L/R/Y/+ blocked, touch preview, D-pad 0 flicker, and B right-click cancel
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.hub_shortcuts_active = true;
        ui.can_switch_skill_tab = true;
        platform::InputFrame idle{};
        fusion.update(dt, idle, make_ctx(ui), evs);

        // Rising edge into Sw[1636] -> immediate auto-snap with 0 MouseMove(0,0) flicker
        ui.is_call_heroine_placement = true;
        ui.is_parallel_selector_active = true;
        ui.is_picture_input_disabled = true;
        ui.targets.push_back(MvInteractiveTarget{-100, {320.0f, 180.0f, 80.0f, 60.0f}, true, true});
        ui.targets.push_back(MvInteractiveTarget{-101, {120.0f, 180.0f, 80.0f, 60.0f}, true, true});
        fusion.update(dt, idle, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -100);
        for (const auto& e : evs) {
            CHECK(!(e.kind == MvInputEventKind::MouseMove && e.x == 0.0f && e.y == 0.0f));
        }

        // L / R / Y / Plus MUST all be blocked during Sw[1636]
        platform::InputFrame blocked{};
        blocked.buttons_down = Btn::L | Btn::R | Btn::Y | Btn::Plus;
        fusion.update(dt, blocked, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::Wheel));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));
        CHECK(fusion.focused_target_id() == -100);

        // D-pad Left switches cleanly to -101 with 0 MouseMove(0,0) flicker
        platform::InputFrame left{};
        left.buttons_down = Btn::Left;
        fusion.update(dt, left, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -101);
        for (const auto& e : evs) {
            CHECK(!(e.kind == MvInputEventKind::MouseMove && e.x == 0.0f && e.y == 0.0f));
        }

        // Open choice box ("要喊谁过来呢？") then cancel it -> MUST re-arm auto-snap immediately!
        ui.is_choice_or_menu = true;
        fusion.update(dt, idle, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 0);

        ui.is_choice_or_menu = false;
        fusion.update(dt, idle, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -101); // Restores focus on nearest spot (-101)!
        for (const auto& e : evs) {
            CHECK(!(e.kind == MvInputEventKind::MouseMove && e.x == 0.0f && e.y == 0.0f));
        }

        // Touch-down / drag previews MouseMove ONLY; release confirms with MouseDown+MouseUp
        platform::InputFrame tdown{};
        tdown.touch_just_pressed = true;
        tdown.touch_down = true;
        tdown.touch_x = 360.0f * (1280.0f / 745.0f);
        tdown.touch_y = 16.0f + 210.0f * (688.0f / 400.0f);
        fusion.update(dt, tdown, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        platform::InputFrame tup{};
        tup.touch_just_released = true;
        tup.touch_x = 360.0f * (1280.0f / 745.0f);
        tup.touch_y = 16.0f + 210.0f * (688.0f / 400.0f);
        fusion.update(dt, tup, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // B cancels Sw[1636] via neutral right-click
        platform::InputFrame cancel{};
        cancel.buttons_down = Btn::B;
        fusion.update(dt, cancel, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 2));
    }

    std::printf("[TEST] SwitchInputFusion (all 16 mechanics + Bug 2/3/Map039 + Sw[78]/Sw[1636] UX) OK\n");
}

// ---------------------------------------------------------------------------
// 2B. Systemic input passthrough & domain/boundary transition tests (#139)
// ---------------------------------------------------------------------------
void test_input_fusion_passthrough_and_transitions() {
    SwitchInputFusion fusion;
    std::vector<MvInputEvent> evs;
    const float dt = 1.0f / 60.0f;

    // 1. DiaryScreen -> FadeOrLoading (is_scene_changing) -> ModalOrMenu (Scene_Save/Scene_Load)
    //    with Btn::A held 10f -> 0 KeyDown(13) until release + fresh press; fresh press fires ONCE
    //    then KeyUp(13) on next frame even if held 30f (no 24f Input.isRepeated('ok') cascade!).
    {
        fusion.reset();
        MvUiInputState diary{};
        diary.is_map_scene = true;
        diary.map_id = 4;
        diary.gameplay_mode = MvGameplayMode::DiaryScreen;
        diary.targets.push_back(MvInteractiveTarget{5, {480.0f, 320.0f, 90.0f, 40.0f}, true, true});

        // Snap to Pic #5 ("保存")
        platform::InputFrame in{};
        in.buttons_down = Btn::Right;
        in.buttons_held = Btn::Right;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(fusion.focused_target_id() == 5);

        // f=0: Press & hold A -> clicks Pic #5
        in = {};
        in.buttons_down = Btn::A;
        in.buttons_held = Btn::A;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));

        // f=1: Scene_Map with is_scene_changing = true -> FadeOrLoading, carried A suppressed!
        MvUiInputState changing = diary;
        changing.is_scene_changing = true;
        in = {};
        in.buttons_held = Btn::A;
        fusion.update(dt, in, make_ctx(changing), evs);
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // f=2..10: Scene_Save (ModalOrMenu) while A remains held -> 0 KeyDown(13)!
        MvUiInputState save_ui{};
        save_ui.is_map_scene = false;
        save_ui.is_choice_or_menu = true;
        for (int f = 0; f < 9; ++f) {
            fusion.update(dt, in, make_ctx(save_ui), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
        }

        // Release A
        in = {};
        fusion.update(dt, in, make_ctx(save_ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));

        // Fresh press & 30-frame hold of A in ModalOrMenu -> KeyDown(13) on f=0, KeyUp(13) on f=1,
        // and ZERO auto-repeat cascade on f=2..29!
        in = {};
        in.buttons_down = Btn::A;
        in.buttons_held = Btn::A;
        fusion.update(dt, in, make_ctx(save_ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));
        CHECK(!has_ev(evs, MvInputEventKind::KeyUp, 13));

        in.buttons_down = 0u;
        fusion.update(dt, in, make_ctx(save_ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 13));

        for (int f = 0; f < 28; ++f) {
            fusion.update(dt, in, make_ctx(save_ui), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
            CHECK(!has_ev(evs, MvInputEventKind::KeyUp, 13));
        }

        // Release and re-press A -> works immediately!
        in = {};
        fusion.update(dt, in, make_ctx(save_ui), evs);
        in.buttons_down = Btn::A;
        in.buttons_held = Btn::A;
        fusion.update(dt, in, make_ctx(save_ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));

        // Direct DiaryScreen -> Scene_Load (without intermediate is_scene_changing frame) also blocks A!
        fusion.reset();
        in = {};
        in.buttons_down = Btn::A;
        in.buttons_held = Btn::A;
        fusion.update(dt, in, make_ctx(diary), evs);
        in.buttons_down = 0u;
        for (int f = 0; f < 10; ++f) {
            fusion.update(dt, in, make_ctx(save_ui), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
        }
    }

    // 2. Carried B (PullUp/Campfire exit choice), carried D-pad/L/R/Left Stick on ModalOrMenu entry,
    //    and B suppression NOT blocking Y in NormalHub!
    {
        for (MvGameplayMode src_mode : {MvGameplayMode::PullUp, MvGameplayMode::CampfireSelect}) {
            fusion.reset();
            MvUiInputState src{};
            src.is_map_scene = true;
            src.map_id = (src_mode == MvGameplayMode::PullUp) ? 101 : 114;
            src.gameplay_mode = src_mode;

            platform::InputFrame in{};
            in.buttons_down = Btn::B;
            in.buttons_held = Btn::B;
            fusion.update(dt, in, make_ctx(src), evs);
            CHECK(has_ev(evs, MvInputEventKind::MouseDown, 2));

            // Exit choice opens while B is still held -> 0 KeyDown(27)!
            MvUiInputState choice = src;
            choice.is_choice_or_menu = true;
            in.buttons_down = 0u;
            for (int f = 0; f < 6; ++f) {
                fusion.update(dt, in, make_ctx(choice), evs);
                CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 27));
            }
            // Release B then press fresh B -> one-shot KeyDown(27) then KeyUp(27)
            in = {};
            fusion.update(dt, in, make_ctx(choice), evs);
            in.buttons_down = Btn::B;
            in.buttons_held = Btn::B;
            fusion.update(dt, in, make_ctx(choice), evs);
            CHECK(has_ev(evs, MvInputEventKind::KeyDown, 27));
            in.buttons_down = 0u;
            fusion.update(dt, in, make_ctx(choice), evs);
            CHECK(has_ev(evs, MvInputEventKind::KeyUp, 27));
        }

        // Carried D-pad/L/R/Left Stick suppressed on ModalOrMenu entry; recenter/release restores repeat
        fusion.reset();
        MvUiInputState hub{};
        hub.is_map_scene = true;
        hub.map_id = 10;
        hub.gameplay_mode = MvGameplayMode::NormalHub;
        hub.hub_shortcuts_active = true;

        platform::InputFrame in{};
        in.buttons_down = Btn::Down | Btn::L | Btn::R;
        in.buttons_held = Btn::Down | Btn::L | Btn::R;
        in.stick_ly = 1.0f;
        fusion.update(dt, in, make_ctx(hub), evs);

        MvUiInputState menu{};
        menu.is_map_scene = false;
        menu.is_choice_or_menu = true;
        in.buttons_down = 0u;
        for (int f = 0; f < 15; ++f) {
            fusion.update(dt, in, make_ctx(menu), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 40));
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 33));
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 34));
        }

        // Release buttons & recenter stick -> fresh D-pad Down holds continuously, fresh stick pulses!
        in = {};
        fusion.update(dt, in, make_ctx(menu), evs);

        in.buttons_down = Btn::Down;
        in.buttons_held = Btn::Down;
        fusion.update(dt, in, make_ctx(menu), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 40));
        in.buttons_down = 0u;
        for (int f = 0; f < 8; ++f) {
            fusion.update(dt, in, make_ctx(menu), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyUp, 40));
        }
        in = {};
        fusion.update(dt, in, make_ctx(menu), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 40));

        in.stick_ly = -1.0f;
        fusion.update(dt, in, make_ctx(menu), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 38));

        // B suppression when returning ModalOrMenu -> NormalHub MUST NOT block fresh Y skill cycle!
        hub.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 31.0f}, true, true});
        in = {};
        in.buttons_down = Btn::B;
        in.buttons_held = Btn::B;
        fusion.update(dt, in, make_ctx(menu), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 27));

        in = {};
        in.buttons_down = Btn::Y;
        in.buttons_held = Btn::B | Btn::Y;
        fusion.update(dt, in, make_ctx(hub), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 27));
        CHECK(fusion.focused_target_id() == -10); // Fresh Y skill cycle works while carried B is suppressed!
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        // And with B still held and NO Y pressed -> B remains suppressed (no MouseDown(2))
        in = {};
        in.buttons_held = Btn::B;
        fusion.update(dt, in, make_ctx(hub), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));
    }

    // 3. Carried A/B/X/Y/ZR on Dialogue entry + intentional multi-beat skip + choice stop +
    //    multi-frame touch tap single KeyDown(13) + blackout Dialogue/Choice non-softlock!
    {
        fusion.reset();
        MvUiInputState hs{};
        hs.is_map_scene = true;
        hs.map_id = 10;
        hs.gameplay_mode = MvGameplayMode::HSceneGauge;

        platform::InputFrame in{};
        in.buttons_down = Btn::A | Btn::B | Btn::X | Btn::Y | Btn::ZR;
        in.buttons_held = Btn::A | Btn::B | Btn::X | Btn::Y | Btn::ZR;
        fusion.update(dt, in, make_ctx(hs), evs);

        MvUiInputState dlg{};
        dlg.is_map_scene = true;
        dlg.map_id = 10;
        dlg.gameplay_mode = MvGameplayMode::NormalHub;
        dlg.is_event_running = true;
        dlg.is_message_busy = true;
        dlg.has_active_dialogue_session = true;

        in.buttons_down = 0u;
        for (int f = 0; f < 6; ++f) {
            fusion.update(dt, in, make_ctx(dlg), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 27));
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 16));
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 17));
        }

        // Release all, then hold A inside Dialogue -> stays held for fast-forward!
        in = {};
        fusion.update(dt, in, make_ctx(dlg), evs);
        in.buttons_down = Btn::A;
        in.buttons_held = Btn::A;
        fusion.update(dt, in, make_ctx(dlg), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));
        in.buttons_down = 0u;
        for (int f = 0; f < 8; ++f) {
            fusion.update(dt, in, make_ctx(dlg), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyUp, 13));
        }

        // Dialogue -> ModalOrMenu while holding A releases Key 13 and emits 0 new KeyDown(13)
        MvUiInputState choice = dlg;
        choice.is_choice_or_menu = true;
        choice.is_choice_queued = true;
        fusion.update(dt, in, make_ctx(choice), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 13));
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));

        // Seamless multi-beat cutscene skip via intentional ZR hold + emergency stop on choice!
        fusion.reset();
        in = {};
        fusion.update(dt, in, make_ctx(dlg), evs);
        in.buttons_down = Btn::ZR;
        in.buttons_held = Btn::ZR;
        fusion.update(dt, in, make_ctx(dlg), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 17));

        // Multi-beat gap frame (MapGameplay during running event) -> drops Ctrl, leaks nothing
        MvUiInputState gap = dlg;
        gap.is_message_busy = false;
        in.buttons_down = 0u;
        fusion.update(dt, in, make_ctx(gap), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 17));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // Beat 2 Dialogue -> resumes KeyDown(17) seamlessly while ZR stays held!
        fusion.update(dt, in, make_ctx(dlg), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 17));

        // Choice queued -> immediately stops skip!
        MvUiInputState dlg_choice_q = dlg;
        dlg_choice_q.is_choice_queued = true;
        fusion.update(dt, in, make_ctx(dlg_choice_q), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 17));
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 17));

        // After choice_queued cleared skip, carried ZR stays suppressed until released!
        fusion.update(dt, in, make_ctx(dlg), evs);
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 17));

        // Multi-frame touch tap in Dialogue emits ONLY ONE KeyDown(13) (no double-advance!)
        fusion.reset();
        int ok_downs = 0;
        platform::InputFrame t0{};
        t0.touch_just_pressed = true;
        t0.touch_down = true;
        fusion.update(dt, t0, make_ctx(dlg), evs);
        if (has_ev(evs, MvInputEventKind::KeyDown, 13)) ++ok_downs;

        platform::InputFrame t1{};
        t1.touch_down = true;
        fusion.update(dt, t1, make_ctx(dlg), evs);
        if (has_ev(evs, MvInputEventKind::KeyDown, 13)) ++ok_downs;
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 13));

        platform::InputFrame t2{};
        t2.touch_just_released = true;
        t2.touch_tapped = true;
        fusion.update(dt, t2, make_ctx(dlg), evs);
        if (has_ev(evs, MvInputEventKind::KeyDown, 13)) ++ok_downs;
        CHECK(ok_downs == 1);

        // Blackout Dialogue & blackout Choice on Scene_Map (`is_screen_fading = true`) stay responsive!
        MvUiInputState blackout_dlg = dlg;
        blackout_dlg.is_screen_fading = true;
        fusion.reset();
        in = {};
        in.buttons_down = Btn::A;
        in.buttons_held = Btn::A;
        fusion.update(dt, in, make_ctx(blackout_dlg), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));

        MvUiInputState blackout_choice = dlg;
        blackout_choice.is_screen_fading = true;
        blackout_choice.is_choice_or_menu = true;
        fusion.reset();
        fusion.update(dt, in, make_ctx(blackout_choice), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));
    }

    // 4. Cross-domain touch release returning from choice box to Sw[1636]/Sw[78] placement
    //    AND stray TouchMove/TouchEnd gated on menu_touch_active_ in ModalOrMenu!
    {
        for (int place_case = 0; place_case < 2; ++place_case) {
            fusion.reset();
            MvUiInputState place{};
            place.is_map_scene = true;
            place.map_id = (place_case == 0) ? 10 : 26;
            place.gameplay_mode =
                (place_case == 0) ? MvGameplayMode::NormalHub : MvGameplayMode::HSceneGauge;
            place.is_call_heroine_placement = (place_case == 0);
            place.is_position_swap = (place_case == 1);
            place.is_picture_input_disabled = true;
            place.is_parallel_selector_active = (place_case == 0);
            place.targets.push_back(MvInteractiveTarget{-100, {320.0f, 180.0f, 80.0f, 60.0f}, true, true});
            place.targets.push_back(MvInteractiveTarget{-101, {120.0f, 180.0f, 80.0f, 60.0f}, true, true});

            // Inside choice box ("要喊谁过来呢？"): finger taps cancel
            MvUiInputState choice = place;
            choice.is_choice_or_menu = true;
            platform::InputFrame td{};
            td.touch_just_pressed = true;
            td.touch_down = true;
            td.touch_x = 640.0f;
            td.touch_y = 360.0f;
            fusion.update(dt, td, make_ctx(choice), evs);
            CHECK(has_ev(evs, MvInputEventKind::TouchStart));

            // Choice closes -> back on placement map while finger is STILL held down!
            platform::InputFrame th{};
            th.touch_down = true;
            th.touch_x = 640.0f;
            th.touch_y = 360.0f;
            fusion.update(dt, th, make_ctx(place), evs);
            CHECK(has_ev(evs, MvInputEventKind::TouchEnd));
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
            // Auto-snap MUST still trigger (need_placement_auto_snap_ was NOT clobbered!)
            CHECK(fusion.focused_target_id() == -100);

            // Finger lifts 1 frame later -> MUST NOT click/confirm placement!
            platform::InputFrame tu{};
            tu.touch_just_released = true;
            tu.touch_tapped = true;
            tu.touch_x = 640.0f;
            tu.touch_y = 360.0f;
            fusion.update(dt, tu, make_ctx(place), evs);
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
            CHECK(!has_ev(evs, MvInputEventKind::MouseUp, 0));

            // Subsequent brand-new touch works normally (preview on down, click on release)
            fusion.update(dt, td, make_ctx(place), evs);
            CHECK(has_ev(evs, MvInputEventKind::MouseMove));
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
            fusion.update(dt, tu, make_ctx(place), evs);
            CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
            CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
        }

        // Stray TouchMove / TouchEnd in ModalOrMenu when menu_touch_active_ == false -> 0 events!
        fusion.reset();
        MvUiInputState menu{};
        menu.is_map_scene = false;
        menu.is_choice_or_menu = true;
        platform::InputFrame stray_move{};
        stray_move.touch_down = true;
        stray_move.touch_x = 640.0f;
        stray_move.touch_y = 360.0f;
        fusion.update(dt, stray_move, make_ctx(menu), evs);
        CHECK(!has_ev(evs, MvInputEventKind::TouchMove));
        CHECK(!has_ev(evs, MvInputEventKind::TouchStart));

        platform::InputFrame stray_end{};
        stray_end.touch_just_released = true;
        stray_end.touch_tapped = true;
        stray_end.touch_x = 640.0f;
        stray_end.touch_y = 360.0f;
        fusion.update(dt, stray_end, make_ctx(menu), evs);
        CHECK(!has_ev(evs, MvInputEventKind::TouchEnd));
        CHECK(!has_ev(evs, MvInputEventKind::TouchStart));
    }

    // 5. Carried A/ZR/X across minigame & HSceneGauge transitions + steady-state HSceneGauge ZR hold
    {
        // CampfireSelect -> CampfireCook with carried A -> 0 premature KeyDown(13)
        fusion.reset();
        MvUiInputState cf_sel{};
        cf_sel.is_map_scene = true;
        cf_sel.map_id = 114;
        cf_sel.gameplay_mode = MvGameplayMode::CampfireSelect;
        platform::InputFrame in{};
        in.buttons_down = Btn::A;
        in.buttons_held = Btn::A;
        fusion.update(dt, in, make_ctx(cf_sel), evs);

        MvUiInputState cf_cook = cf_sel;
        cf_cook.gameplay_mode = MvGameplayMode::CampfireCook;
        in.buttons_down = 0u;
        for (int f = 0; f < 5; ++f) {
            fusion.update(dt, in, make_ctx(cf_cook), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
        }
        in = {};
        fusion.update(dt, in, make_ctx(cf_cook), evs);
        in.buttons_down = Btn::A;
        in.buttons_held = Btn::A;
        fusion.update(dt, in, make_ctx(cf_cook), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 13));

        // Dialogue -> MenkoBattle with carried A|ZR -> 0 premature KeyDown(13)
        fusion.reset();
        MvUiInputState dlg{};
        dlg.is_map_scene = true;
        dlg.map_id = 10;
        dlg.is_message_busy = true;
        in = {};
        in.buttons_down = Btn::A | Btn::ZR;
        in.buttons_held = Btn::A | Btn::ZR;
        fusion.update(dt, in, make_ctx(dlg), evs);

        MvUiInputState menko{};
        menko.is_map_scene = true;
        menko.map_id = 10;
        menko.gameplay_mode = MvGameplayMode::MenkoBattle;
        in.buttons_down = 0u;
        fusion.update(dt, in, make_ctx(menko), evs);
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));

        // NormalHub -> RingToss, Calligraphy, PullUp, FishingHit, MathDrill, Dishwash with carried A|ZR
        const MvGameplayMode hold_modes[] = {
            MvGameplayMode::RingToss,    MvGameplayMode::Calligraphy,
            MvGameplayMode::PullUp,      MvGameplayMode::FishingHit,
            MvGameplayMode::MathDrill,   MvGameplayMode::Dishwash,
        };
        for (MvGameplayMode hm : hold_modes) {
            fusion.reset();
            MvUiInputState src{};
            src.is_map_scene = true;
            src.map_id = 10;
            src.is_message_busy = true;
            in = {};
            in.buttons_down = Btn::A | Btn::ZR;
            in.buttons_held = Btn::A | Btn::ZR;
            fusion.update(dt, in, make_ctx(src), evs);

            MvUiInputState dst{};
            dst.is_map_scene = true;
            dst.map_id = 10;
            dst.gameplay_mode = hm;
            in.buttons_down = 0u;
            for (int f = 0; f < 5; ++f) {
                fusion.update(dt, in, make_ctx(dst), evs);
                CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
            }
        }

        // Dialogue / Modal / Sw[78] -> HSceneGauge with carried X|ZR (both gamepad AND touch+JoyCon!)
        for (int src_case = 0; src_case < 3; ++src_case) {
            fusion.reset();
            MvUiInputState src{};
            src.is_map_scene = (src_case != 1);
            src.map_id = (src_case != 1) ? 26 : 0;
            src.gameplay_mode = (src_case == 2) ? MvGameplayMode::HSceneGauge
                                                : MvGameplayMode::NormalHub;
            src.is_message_busy = (src_case == 0);
            src.is_choice_or_menu = (src_case == 1);
            src.is_position_swap = (src_case == 2);
            in = {};
            in.buttons_down = Btn::X | Btn::ZR;
            in.buttons_held = Btn::X | Btn::ZR;
            fusion.update(dt, in, make_ctx(src), evs);

            MvUiInputState hs{};
            hs.is_map_scene = true;
            hs.map_id = 26;
            hs.gameplay_mode = MvGameplayMode::HSceneGauge;
            in.buttons_down = 0u;
            fusion.update(dt, in, make_ctx(hs), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

            // Touch+JoyCon path on next frame while X is STILL held -> still 0 accidental Cum!
            platform::InputFrame tj{};
            tj.touch_just_pressed = true;
            tj.touch_down = true;
            tj.touch_x = 640.0f;
            tj.touch_y = 360.0f;
            tj.buttons_held = Btn::X;
            fusion.update(dt, tj, make_ctx(hs), evs);
            CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
        }

        // Steady-state HSceneGauge continuous ZR hold stays 100% uninterrupted!
        fusion.reset();
        MvUiInputState hs{};
        hs.is_map_scene = true;
        hs.map_id = 26;
        hs.gameplay_mode = MvGameplayMode::HSceneGauge;
        in = {};
        in.buttons_down = Btn::ZR;
        in.buttons_held = Btn::ZR;
        fusion.update(dt, in, make_ctx(hs), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        in.buttons_down = 0u;
        for (int f = 0; f < 20; ++f) {
            fusion.update(dt, in, make_ctx(hs), evs);
            CHECK(!has_ev(evs, MvInputEventKind::MouseUp, 0));
        }
    }

    // 6. FadeOrLoading (is_fading || is_scene_changing) releases held mouse/keys/gauge/menu_touch_active_
    //    AND flush_transient_inputs() suppresses carried buttons on next update!
    {
        // MathDrill gauge assist active -> is_screen_fading releases MouseUp(0) & clears tier
        fusion.reset();
        MvUiInputState math{};
        math.is_map_scene = true;
        math.map_id = 34;
        math.gameplay_mode = MvGameplayMode::MathDrill;
        math.gauge_bar_y = 350;
        math.gauge_level = 0;
        platform::InputFrame in{};
        in.buttons_down = Btn::Up;
        fusion.update(dt, in, make_ctx(math), evs);
        CHECK(fusion.gauge_assist_tier() == 1);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));

        math.is_screen_fading = true;
        in = {};
        fusion.update(dt, in, make_ctx(math), evs);
        CHECK(fusion.gauge_assist_tier() == 0);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // Dialogue holding Ctrl -> is_scene_changing releases KeyUp(17)
        fusion.reset();
        MvUiInputState dlg{};
        dlg.is_map_scene = true;
        dlg.map_id = 10;
        dlg.is_message_busy = true;
        in = {};
        in.buttons_down = Btn::ZR;
        in.buttons_held = Btn::ZR;
        fusion.update(dt, in, make_ctx(dlg), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyDown, 17));

        dlg.is_scene_changing = true;
        in.buttons_down = 0u;
        fusion.update(dt, in, make_ctx(dlg), evs);
        CHECK(has_ev(evs, MvInputEventKind::KeyUp, 17));

        // ModalOrMenu with active touch -> non-Map fade (`!is_map && is_screen_fading`) emits TouchEnd
        fusion.reset();
        MvUiInputState menu{};
        menu.is_map_scene = false;
        menu.is_choice_or_menu = true;
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 640.0f;
        in.touch_y = 360.0f;
        fusion.update(dt, in, make_ctx(menu), evs);
        CHECK(has_ev(evs, MvInputEventKind::TouchStart));

        menu.is_screen_fading = true;
        in = {};
        in.touch_down = true;
        in.touch_x = 640.0f;
        in.touch_y = 360.0f;
        fusion.update(dt, in, make_ctx(menu), evs);
        CHECK(has_ev(evs, MvInputEventKind::TouchEnd));

        // flush_transient_inputs() arms carried-button suppression on the next update()
        fusion.reset();
        MvUiInputState save_ui{};
        save_ui.is_map_scene = false;
        save_ui.is_choice_or_menu = true;
        evs.clear();
        fusion.flush_transient_inputs(evs);
        in = {};
        in.buttons_held = Btn::A; // Carried from before focus-loss
        fusion.update(dt, in, make_ctx(save_ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::KeyDown, 13));
    }

    std::printf("[TEST] SwitchInputFusion (unified domain/boundary anti-passthrough, all 8 classes) OK\n");
}

// ---------------------------------------------------------------------------
// 2C. Systemic click/hover CE synchronization, direct shortcuts & RightPanel cadence (#152)
// ---------------------------------------------------------------------------
void test_input_fusion_hover_ce_and_shortcuts() {
    SwitchInputFusion fusion;
    std::vector<MvInputEvent> evs;
    const float dt = 1.0f / 60.0f;

    // 1. PendingSyntheticClick: waits across 2-tick CE0010/CE0397 hover CE, fires immediately
    //    when is_hover_event_running clears, respects kMaxHoverCeWaitFrames cap, and emits
    //    ZERO redundant MouseMove during phase 1 (eliminates trigger=11 CE0164 spam!).
    {
        // (a) Standard touch tap with neutral break + 2-tick hover CE (CE0010)
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;

        // Prime has_sent_onscreen_mouse_ at another spot via stick
        platform::InputFrame in{};
        in.stick_lx = -1.0f;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));

        // f=0: Touch tap on Pic #20 -> emits neutral break MM(0,0) only
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 900.0f;
        in.touch_y = 360.0f;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);

        // f=1: phase 0 -> 1 emits MouseMove(tx, ty) ONCE
        in = {};
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x > 400.0f);

        // f=2: phase 1 hover tick 1 (2 -> 1) -> ZERO MouseMove, ZERO MouseDown
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(evs.empty());

        // f=3: phase 1 hover tick 2 (1 -> 0), CE0010 wait(1) running -> waits, ZERO MouseMove!
        ui.is_hover_event_running = true;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(evs.empty());

        // f=4: CE0010 code 119 2nd tick still running -> waits, ZERO MouseMove!
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(evs.empty());

        // f=5: CE0010 finishes -> IMMEDIATELY fires MouseDown(0) with ZERO redundant MouseMove!
        ui.is_hover_event_running = false;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(!has_ev(evs, MvInputEventKind::MouseUp, 0));

        // f=6: phase 3 emits MouseUp(0)
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // (b) Safety cap: stuck is_hover_event_running == true MUST force MouseDown after cap!
        fusion.reset();
        ui.is_hover_event_running = false;
        in = {};
        in.touch_just_pressed = true;
        in.touch_down = true;
        in.touch_x = 900.0f;
        in.touch_y = 360.0f;
        fusion.update(dt, in, make_ctx(ui), evs); // f=0: MM(tx, ty) (!has_sent -> phase 1)
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        in = {};
        ui.is_hover_event_running = true;
        fusion.update(dt, in, make_ctx(ui), evs); // f=1: hover_frames_left 2->1
        CHECK(evs.empty());
        // f=2..7: hover_frames_left hits 0 on f=2 and consumes all kMaxHoverCeWaitFrames (6) ticks
        for (int w = 0; w < SwitchInputFusion::kMaxHoverCeWaitFrames; ++w) {
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK_MSG(evs.empty(), "Expected silent wait while hover_wait_cap > 0");
        }
        // Next frame: cap exhausted -> MUST force MouseDown(0) even though hover_ce_running==true!
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
    }

    // 2. DiaryScreen L/R/Y: clears stale focus, survives CE0302 wait(1), ignores duplicate mid-flight
    //    press on same arrow, and fires 1-frame instant repeat when already on that arrow!
    {
        fusion.reset();
        MvUiInputState diary{};
        diary.is_map_scene = true;
        diary.map_id = 4;
        diary.gameplay_mode = MvGameplayMode::DiaryScreen;
        diary.targets.push_back(MvInteractiveTarget{14, {124.0f, 175.0f, 32.0f, 39.0f}, true, true});
        diary.targets.push_back(MvInteractiveTarget{15, {600.0f, 175.0f, 32.0f, 39.0f}, true, true});
        diary.targets.push_back(MvInteractiveTarget{17, {650.0f, 10.0f, 48.0f, 40.0f}, true, true});

        // Snap focus onto Pic #14 first (so stale focus + has_sent_onscreen_mouse_ are both set)
        platform::InputFrame in{};
        in.buttons_down = Btn::Left;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(fusion.focused_target_id() == 14);
        in = {};
        fusion.update(dt, in, make_ctx(diary), evs);

        // Press R -> MUST clear focus to 0 immediately, sync pointer to #15, emit neutral MM(0,0)!
        in = {};
        in.buttons_down = Btn::R;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(!fusion.pointer_visible());
        CHECK(std::fabs(fusion.pointer_x() - 616.0f) < 1.0f);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);

        // Pressing R AGAIN mid-flight on f=1 MUST NOT restart phase 0 (must arrive at #15 cleanly)!
        in = {};
        in.buttons_down = Btn::R;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              std::fabs(evs[0].x - 616.0f) < 1.0f);

        // f=2: hover tick 1; f=3: hover tick 2 while CE0302 wait(1) is active -> waits!
        in = {};
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(evs.empty());
        diary.is_hover_event_running = true;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(evs.empty());

        // f=4: CE0302 finishes -> MouseDown(0) at #15! f=5: MouseUp(0)!
        diary.is_hover_event_running = false;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // Repeat R while already at #15:
        // (a) !is_hover_event_running -> instant 1-frame click (MouseDown + MouseUp same frame!)
        in = {};
        in.buttons_down = Btn::R;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // (b) is_hover_event_running == true -> defers until !is_hover_event_running, zero MM spam!
        diary.is_hover_event_running = true;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(evs.empty()); // Already within 1px of #15 -> zero redundant MouseMove!
        diary.is_hover_event_running = false;
        in = {};
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // Press Y -> clears any focus, neutral-breaks from #15 to #17, and fires cleanly!
        in = {};
        in.buttons_down = Btn::Right;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(fusion.focused_target_id() != 0);
        in = {};
        in.buttons_down = Btn::Y;
        fusion.update(dt, in, make_ctx(diary), evs);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(std::fabs(fusion.pointer_x() - 674.0f) < 1.0f);
    }

    // 3. emit_or_defer_pcc_click: quick D-pad + A defers while is_hover_event_running == true
    //    across all 7 PCC modes AND pending_snap_hover_.click_after_arrive!
    {
        const MvGameplayMode pcc_modes[] = {
            MvGameplayMode::NormalHub,  MvGameplayMode::DiaryScreen, MvGameplayMode::SleepDrag,
            MvGameplayMode::HSceneGauge, MvGameplayMode::MenkoMaint, MvGameplayMode::CameraAim,
            MvGameplayMode::LaptopApp,
        };
        for (MvGameplayMode m : pcc_modes) {
            fusion.reset();
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = (m == MvGameplayMode::DiaryScreen) ? 4 : 10;
            ui.gameplay_mode = m;
            ui.targets.push_back(MvInteractiveTarget{20, {120.0f, 150.0f, 60.0f, 60.0f}, true, true});
            ui.targets.push_back(MvInteractiveTarget{21, {520.0f, 150.0f, 60.0f, 60.0f}, true, true});

            // Focus target 21 (using Up for MenkoMaint since MenkoMaint Left/Right are direct shortcuts)
            platform::InputFrame in{};
            in.buttons_down = (m == MvGameplayMode::MenkoMaint) ? Btn::Up : Btn::Right;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(fusion.focused_target_id() != 0);
            in = {};
            fusion.update(dt, in, make_ctx(ui), evs); // Settle snap hover

            // Press A while hover CE is running -> MUST defer cleanly with ZERO redundant MouseMove!
            ui.is_hover_event_running = true;
            in = {};
            in.buttons_down = Btn::A;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));
            CHECK(!has_ev(evs, MvInputEventKind::MouseMove));

            // Still running next tick -> still waiting
            in = {};
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(evs.empty());

            // Hover CE finishes -> immediately emits MouseDown(0), then MouseUp(0) next frame!
            ui.is_hover_event_running = false;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

            // When is_hover_event_running == false, pressing A fires immediately in 1 frame!
            in = {};
            in.buttons_down = Btn::A;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
            CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
        }

        // pending_snap_hover_.click_after_arrive while is_hover_event_running == true defers cleanly
        // (and MUST NOT double-step on the arrival frame!)
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.targets.push_back(MvInteractiveTarget{20, {120.0f, 150.0f, 60.0f, 60.0f}, true, true});
        ui.targets.push_back(MvInteractiveTarget{21, {520.0f, 150.0f, 60.0f, 60.0f}, true, true});

        platform::InputFrame in{};
        in.buttons_down = Btn::Right;
        fusion.update(dt, in, make_ctx(ui), evs); // Snap to 21
        in = {};
        in.buttons_down = Btn::Left | Btn::A;
        fusion.update(dt, in, make_ctx(ui), evs); // Neutral break MM(0,0) + click_after_arrive=true
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // Arrival frame while hover CE is running -> emits MouseMove(20) ONLY, defers MouseDown!
        ui.is_hover_event_running = true;
        in = {};
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // Hover CE clears -> fires MouseDown(0), then MouseUp(0)
        ui.is_hover_event_running = false;
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        fusion.update(dt, in, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
    }

    // 4. RightPanelPage1 & Page2: Down(f=0) -> A(f=1) defers past 2-frame EV008 code-119 cadence!
    for (MvGameplayMode rp_mode : {MvGameplayMode::RightPanelPage1, MvGameplayMode::RightPanelPage2}) {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = rp_mode;

        // Prime initial slot 0 and let it settle (>= 2 frames)
        platform::InputFrame idle{};
        fusion.update(dt, idle, make_ctx(ui), evs);
        fusion.update(dt, idle, make_ctx(ui), evs);
        fusion.update(dt, idle, make_ctx(ui), evs);

        // f=0: Down moves to slot 1 and arms panel_hover_settle_frames_=2
        platform::InputFrame down{};
        down.buttons_down = Btn::Down;
        fusion.update(dt, down, make_ctx(ui), evs);
        CHECK(fusion.right_panel_index() == 1);
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));

        // f=1: A pressed 1 frame after Down -> MUST defer MouseDown to f=2!
        platform::InputFrame press_a{};
        press_a.buttons_down = Btn::A;
        fusion.update(dt, press_a, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        // f=2: MouseDown fires at slot 1 (y == 82.0f)! f=3: MouseUp!
        fusion.update(dt, idle, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        bool hit_slot1 = false;
        for (const auto& e : evs) {
            if (e.kind == MvInputEventKind::MouseDown && e.button == 0 &&
                std::fabs(e.x - 657.0f) < 1.0f && std::fabs(e.y - 82.0f) < 1.0f) {
                hit_slot1 = true;
            }
        }
        CHECK(hit_slot1);
        fusion.update(dt, idle, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // Down(f=0) -> idle(f=1) -> A(f=2): settled after 2 frames, clicks immediately on f=2!
        fusion.update(dt, down, make_ctx(ui), evs);
        CHECK(fusion.right_panel_index() == 2);
        fusion.update(dt, idle, make_ctx(ui), evs);
        fusion.update(dt, press_a, make_ctx(ui), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
    }

    // 5. NormalHub Plus (Pic #78) & MenkoMaint L/R/B (Pic #5 END): clear stale focus & wait hover CE!
    {
        // NormalHub Plus
        fusion.reset();
        MvUiInputState hub{};
        hub.is_map_scene = true;
        hub.map_id = 10;
        hub.gameplay_mode = MvGameplayMode::NormalHub;
        hub.hub_shortcuts_active = true;
        hub.targets.push_back(MvInteractiveTarget{20, {320.0f, 150.0f, 80.0f, 120.0f}, true, true});
        hub.targets.push_back(MvInteractiveTarget{78, {30.0f, 260.0f, 60.0f, 60.0f}, true, true});

        platform::InputFrame in{};
        in.buttons_down = Btn::Right;
        fusion.update(dt, in, make_ctx(hub), evs);
        CHECK(fusion.focused_target_id() != 0);

        in = {};
        in.buttons_down = Btn::Plus;
        fusion.update(dt, in, make_ctx(hub), evs);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(!fusion.pointer_visible());
        CHECK(std::fabs(fusion.pointer_x() - 60.0f) < 1.0f);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f); // Neutral break

        in = {};
        fusion.update(dt, in, make_ctx(hub), evs); // f=1: arrive at #78
        CHECK(has_ev(evs, MvInputEventKind::MouseMove));
        fusion.update(dt, in, make_ctx(hub), evs); // f=2: hover tick 1
        CHECK(evs.empty());
        hub.is_hover_event_running = true;
        fusion.update(dt, in, make_ctx(hub), evs); // f=3: hover tick 2 + CE0010 wait(1)
        CHECK(evs.empty());
        fusion.update(dt, in, make_ctx(hub), evs); // f=4: CE0010 code 119 2nd tick
        CHECK(evs.empty());
        hub.is_hover_event_running = false;
        fusion.update(dt, in, make_ctx(hub), evs); // f=5: MouseDown(0) at #78!
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        fusion.update(dt, in, make_ctx(hub), evs); // f=6: MouseUp(0)
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // MenkoMaint L / R / B (Pic #5 END)
        fusion.reset();
        MvUiInputState mm{};
        mm.is_map_scene = true;
        mm.map_id = 150;
        mm.gameplay_mode = MvGameplayMode::MenkoMaint;
        mm.targets.push_back(MvInteractiveTarget{5, {40.0f, 270.0f, 32.0f, 40.0f}, true, true});
        mm.targets.push_back(MvInteractiveTarget{12, {200.0f, 200.0f, 60.0f, 60.0f}, true, true});

        for (std::uint64_t shortcut : {Btn::L, Btn::R}) {
            in = {};
            in.buttons_down = Btn::Up;
            fusion.update(dt, in, make_ctx(mm), evs);
            CHECK(fusion.focused_target_id() != 0);
            in = {};
            in.buttons_down = shortcut;
            fusion.update(dt, in, make_ctx(mm), evs);
            CHECK(fusion.focused_target_id() == 0);
            CHECK(!fusion.pointer_visible());
            CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        }

        // MenkoMaint B -> clears focus, neutral break, waits kTouchHoverSynthFrames + CE0780!
        in = {};
        in.buttons_down = Btn::Up;
        fusion.update(dt, in, make_ctx(mm), evs);
        CHECK(fusion.focused_target_id() != 0);
        in = {};
        in.buttons_down = Btn::B;
        fusion.update(dt, in, make_ctx(mm), evs);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(!fusion.pointer_visible());
        CHECK(std::fabs(fusion.pointer_x() - 56.0f) < 1.0f);
        in = {};
        fusion.update(dt, in, make_ctx(mm), evs); // arrive #5
        fusion.update(dt, in, make_ctx(mm), evs); // hover 1
        mm.is_hover_event_running = true;
        fusion.update(dt, in, make_ctx(mm), evs); // hover 2 + CE0780 wait(1)
        CHECK(evs.empty());
        mm.is_hover_event_running = false;
        fusion.update(dt, in, make_ctx(mm), evs); // MouseDown(0)
        CHECK(has_ev(evs, MvInputEventKind::MouseDown, 0));
        fusion.update(dt, in, make_ctx(mm), evs); // MouseUp(0)
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));
    }

    // 6. Live focused target hit_x/hit_y coordinate sync:
    //    (a) SleepDrag scroll (`L/R` wheel) moves focused target -> reconcile_post_step_ui refreshes
    //        ptr_x/ptr_y with ZERO idle MouseMove spam; Btn::A routes via synthetic click to NEW coords!
    //    (b) NormalHub Pic #70 / Pic #20 pose/custom click-point swap -> Btn::A & Menko Btn::B click
    //        NEW (hit_x, hit_y) cleanly without stale MV TouchInput coords, while stationary stays 1-frame!
    //    (c) Target shifting during 1-frame neutral break (`pending_snap_hover_`) arrives at LIVE coords!
    {
        auto find_ev_pos = [](const std::vector<MvInputEvent>& v, MvInputEventKind k, int btn,
                              float& ox, float& oy) -> bool {
            for (const auto& e : v) {
                if (e.kind == k && e.button == btn) {
                    ox = e.x;
                    oy = e.y;
                    return true;
                }
            }
            return false;
        };

        // (a) SleepDrag L/R scroll moves focused Pic #28 (`Glide_(footJudgment)`) vertically
        fusion.reset();
        MvUiInputState sl{};
        sl.is_map_scene = true;
        sl.map_id = 18;
        sl.gameplay_mode = MvGameplayMode::SleepDrag;
        sl.targets.push_back(
            MvInteractiveTarget{28, {141.0f, 300.0f, 474.0f, 95.0f}, true, true, true, 378.0f, 355.0f});

        platform::InputFrame in{};
        in.buttons_down = Btn::Down;
        fusion.update(dt, in, make_ctx(sl), evs); // Snap to Pic #28 (initial opaque hit 378, 355)
        CHECK(fusion.focused_target_id() == 28);
        CHECK(std::fabs(fusion.pointer_x() - 378.0f) < 0.5f &&
              std::fabs(fusion.pointer_y() - 355.0f) < 0.5f);
        fusion.reconcile_post_step_ui(sl);

        // Stationary idle frames -> ZERO MouseMove spam!
        in = {};
        for (int f = 0; f < 4; ++f) {
            fusion.update(dt, in, make_ctx(sl), evs);
            CHECK_MSG(!has_ev(evs, MvInputEventKind::MouseMove),
                      "Stationary SleepDrag focused target must emit ZERO MouseMove!");
            fusion.reconcile_post_step_ui(sl);
        }

        // Scroll with L (Wheel -120) -> MV scrolls Pic #28 up to custom hit (378, 210)
        in = {};
        in.buttons_down = Btn::L;
        fusion.update(dt, in, make_ctx(sl), evs);
        CHECK(has_ev(evs, MvInputEventKind::Wheel));
        CHECK(!has_ev(evs, MvInputEventKind::MouseMove));
        sl.targets[0].rect = {141.0f, 155.0f, 474.0f, 95.0f};
        sl.targets[0].click_x = 378.0f;
        sl.targets[0].click_y = 210.0f;
        fusion.reconcile_post_step_ui(sl);
        CHECK(fusion.focused_target_id() == 28);
        CHECK(std::fabs(fusion.pointer_x() - 378.0f) < 0.5f &&
              std::fabs(fusion.pointer_y() - 210.0f) < 0.5f);

        // Idle after scroll -> still ZERO MouseMove spam!
        in = {};
        fusion.update(dt, in, make_ctx(sl), evs);
        CHECK(evs.empty());

        // Press A -> neutral break MM(0,0), then MM(378,210), settle hover + hover CE, then MouseDown(378,210)!
        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(sl), evs);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        in = {};
        fusion.update(dt, in, make_ctx(sl), evs); // f=1: land TouchInput at new scrolled (378, 210)
        float mx = 0.0f, my = 0.0f;
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseMove, 0, mx, my));
        CHECK(std::fabs(mx - 378.0f) < 0.5f && std::fabs(my - 210.0f) < 0.5f);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 0));

        fusion.update(dt, in, make_ctx(sl), evs); // f=2: hover settle 1 (0 MouseMove!)
        CHECK(evs.empty());
        sl.is_hover_event_running = true;
        fusion.update(dt, in, make_ctx(sl), evs); // f=3: hover settle 2 + CE0397 running
        CHECK(evs.empty());
        sl.is_hover_event_running = false;
        fusion.update(dt, in, make_ctx(sl), evs); // f=4: MouseDown(0) at NEW (378, 210)!
        CHECK(!has_ev(evs, MvInputEventKind::MouseMove));
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 0, mx, my));
        CHECK(std::fabs(mx - 378.0f) < 0.5f && std::fabs(my - 210.0f) < 0.5f);
        fusion.update(dt, in, make_ctx(sl), evs); // f=5: MouseUp(0) at NEW (378, 210)
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseUp, 0, mx, my));
        CHECK(std::fabs(mx - 378.0f) < 0.5f && std::fabs(my - 210.0f) < 0.5f);

        // Second A while stationary at (378, 210) -> instant 1-frame click at (378, 210)!
        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(sl), evs);
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 0, mx, my));
        CHECK(std::fabs(mx - 378.0f) < 0.5f && std::fabs(my - 210.0f) < 0.5f);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 0));

        // (b) NormalHub Pic #70 (`Time_*`) & Pic #20 (`MAP1/` heroine) custom click-point swap:
        //     Both Btn::A (interact/TimeSkip) and Btn::X (Menko trigger=2) refresh & click NEW hit!
        fusion.reset();
        MvUiInputState hub{};
        hub.is_map_scene = true;
        hub.map_id = 10;
        hub.hub_shortcuts_active = true;
        hub.can_menko_challenge = true;
        hub.gameplay_mode = MvGameplayMode::NormalHub;
        hub.targets.push_back(
            MvInteractiveTarget{20, {200.0f, 120.0f, 90.0f, 140.0f}, true, true, true, 245.0f, 190.0f, true});
        hub.targets.push_back(
            MvInteractiveTarget{70, {580.0f, 351.0f, 165.0f, 45.0f}, true, true, true, 664.0f, 386.0f, false});

        // Snap to Pic #20 first
        in = {};
        in.buttons_down = Btn::Left;
        fusion.update(dt, in, make_ctx(hub), evs);
        CHECK(fusion.focused_target_id() == 20);
        CHECK(std::fabs(fusion.pointer_x() - 245.0f) < 0.5f &&
              std::fabs(fusion.pointer_y() - 190.0f) < 0.5f);

        // Stationary Btn::X (Menko) -> immediate 1-frame right-click at (245, 190)
        in = {};
        in.buttons_down = Btn::X;
        fusion.update(dt, in, make_ctx(hub), evs);
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 2, mx, my));
        CHECK(std::fabs(mx - 245.0f) < 0.5f && std::fabs(my - 190.0f) < 0.5f);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 2));

        // Pic #20 swaps pose/custom hit to (272, 232) WITHOUT calling reconcile_post_step_ui first:
        // Btn::X MUST STILL refresh live hit coords before clicking Menko!
        hub.targets[0].click_x = 272.0f;
        hub.targets[0].click_y = 232.0f;
        in = {};
        in.buttons_down = Btn::X;
        fusion.update(dt, in, make_ctx(hub), evs);
        CHECK(std::fabs(fusion.pointer_x() - 272.0f) < 0.5f &&
              std::fabs(fusion.pointer_y() - 232.0f) < 0.5f);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        in = {};
        fusion.update(dt, in, make_ctx(hub), evs); // f=1: arrive at (272, 232)
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseMove, 0, mx, my));
        CHECK(std::fabs(mx - 272.0f) < 0.5f && std::fabs(my - 232.0f) < 0.5f);
        fusion.update(dt, in, make_ctx(hub), evs); // f=2: hover 1
        CHECK(evs.empty());
        fusion.update(dt, in, make_ctx(hub), evs); // f=3: hover 2 -> MouseDown(2) at (272, 232)!
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 2, mx, my));
        CHECK(std::fabs(mx - 272.0f) < 0.5f && std::fabs(my - 232.0f) < 0.5f);
        fusion.update(dt, in, make_ctx(hub), evs); // f=4: MouseUp(2)
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseUp, 2, mx, my));
        CHECK(std::fabs(mx - 272.0f) < 0.5f && std::fabs(my - 232.0f) < 0.5f);

        // (c) Snap from Pic #20 to Pic #70 (triggers 1-frame neutral break) AND Pic #70 shifts
        //     during that neutral-break frame -> arrives directly at NEW (650, 388)!
        in = {};
        in.buttons_down = Btn::Right;
        fusion.update(dt, in, make_ctx(hub), evs); // Neutral break MM(0,0) toward #70
        CHECK(fusion.focused_target_id() == 70);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);

        hub.targets[1].click_x = 650.0f;
        hub.targets[1].click_y = 388.0f;
        fusion.reconcile_post_step_ui(hub); // pending_snap_hover_.active -> must not corrupt state
        in = {};
        fusion.update(dt, in, make_ctx(hub), evs); // Arrival frame lands on live (650, 388)!
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseMove, 0, mx, my));
        CHECK(std::fabs(mx - 650.0f) < 0.5f && std::fabs(my - 388.0f) < 0.5f);
        CHECK(std::fabs(fusion.pointer_x() - 650.0f) < 0.5f &&
              std::fabs(fusion.pointer_y() - 388.0f) < 0.5f);

        // Now Pic #70 changes time plate (custom click shifts to (620, 372)) -> reconcile + Btn::A!
        hub.targets[1].click_x = 620.0f;
        hub.targets[1].click_y = 372.0f;
        fusion.reconcile_post_step_ui(hub);
        CHECK(std::fabs(fusion.pointer_x() - 620.0f) < 0.5f &&
              std::fabs(fusion.pointer_y() - 372.0f) < 0.5f);

        in = {};
        in.buttons_down = Btn::A;
        fusion.update(dt, in, make_ctx(hub), evs); // Neutral break MM(0,0)
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);
        in = {};
        fusion.update(dt, in, make_ctx(hub), evs); // Land at (620, 372)
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseMove, 0, mx, my));
        CHECK(std::fabs(mx - 620.0f) < 0.5f && std::fabs(my - 372.0f) < 0.5f);
        fusion.update(dt, in, make_ctx(hub), evs); // Hover 1
        CHECK(evs.empty());
        fusion.update(dt, in, make_ctx(hub), evs); // Hover 2 -> MouseDown(0) at (620, 372)
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 0, mx, my));
        CHECK(std::fabs(mx - 620.0f) < 0.5f && std::fabs(my - 372.0f) < 0.5f);
        fusion.update(dt, in, make_ctx(hub), evs); // MouseUp(0)
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseUp, 0, mx, my));
        CHECK(std::fabs(mx - 620.0f) < 0.5f && std::fabs(my - 372.0f) < 0.5f);
    }

    std::printf("[TEST] SwitchInputFusion (hover-CE sync + clean shortcuts + RightPanel 2f cadence + live target sync) OK\n");
}

// ---------------------------------------------------------------------------
// 3. SwitchGamepadOverlay unit checks (zero masks, auto-hide, zero double-highlight)
// ---------------------------------------------------------------------------
void test_gamepad_overlay() {
    const ui::ThemePalette pal = ui::ThemePalette::dark();
    SwitchGamepadOverlay ov;
    MvRenderFrame frame;

    // Tutorial card active -> MUST emit 0 quads (zero top-layer masks/overlaps!)
    {
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 34;
        ui.gameplay_mode = MvGameplayMode::MathDrill;
        ui.is_tutorial_overlay_active = true;
        frame.clear();
        ov.append_to_frame(ui, 0, pal, frame, 2);
        CHECK(ov.last_badge_count() == 0u && frame.commands.empty());
    }

    // Active MathDrill (non-tutorial) with Tier 2 assist -> emits badges + tier marker
    {
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 34;
        ui.gameplay_mode = MvGameplayMode::MathDrill;
        ui.is_picture_input_disabled = true; // Sw[7]=ON during minigames must STILL show minigame badges!
        frame.clear();
        ov.append_to_frame(ui, 0, pal, frame, 2);
        CHECK(ov.last_badge_count() == 3u);
        CHECK(frame.surfaces.contains(SwitchGamepadOverlay::kOverlaySurfaceId));
    }

    // RightPanelPage2 -> badges shown, NO focus frame (prevents double highlight over Pic #99!)
    {
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::RightPanelPage2;
        ui.targets.push_back(MvInteractiveTarget{71, {584.0f, 23.0f, 146.0f, 38.0f}, true, true});
        frame.clear();
        ov.append_to_frame(ui, 71, pal, frame, 0);
        CHECK(ov.last_badge_count() == 2u);
        CHECK(!ov.last_drew_focus_frame());
    }

    // NormalHub Map010 with focused Pic #-64 arrow -> draws focus frame + badges,
    // with ZERO interior washout fill and [A] badge placed strictly OUTSIDE target rect!
    {
        CHECK(pal.focus_frame_glow.a == 0u);
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.hub_shortcuts_active = true;
        ui.can_switch_skill_tab = true;
        const rhi::RectF arrow_rc{300.0f, 120.0f, 40.0f, 40.0f};
        ui.targets.push_back(MvInteractiveTarget{-64, arrow_rc, true, true});
        frame.clear();
        ov.append_to_frame(ui, -64, pal, frame, 0);
        CHECK(ov.last_drew_focus_frame());
        CHECK(ov.last_badge_count() == 3u); // HubMenuB + SkillLR + FocusA
        // Last quad is the FocusA badge; verify zero overlap with arrow_rc.
        const auto& a_cmd = frame.commands.back();
        CHECK(a_cmd.surface == SwitchGamepadOverlay::kOverlaySurfaceId);
        CHECK(a_cmd.pos_xy[0] >= arrow_rc.x + arrow_rc.w + 4.0f);
    }

    // Map017 Title screen focused button (`— 开始游戏 —` at {70, 190, 176, 15}):
    // 1. ZERO solid quad covers button interior (zero washout over calligraphy on white bg!).
    // 2. [A] circle badge sits strictly OUTSIDE the right edge (>= 246 + 4) so right `—` is never occluded.
    {
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 17;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        const rhi::RectF btn_rc{70.0f, 190.0f, 176.0f, 15.0f};
        ui.targets.push_back(MvInteractiveTarget{4, btn_rc, true, true});
        frame.clear();
        ov.append_to_frame(ui, 4, pal, frame, 0);
        CHECK(ov.last_drew_focus_frame());
        CHECK(ov.last_badge_count() == 1u); // FocusA only
        for (const auto& cmd : frame.commands) {
            if (cmd.is_solid) {
                const float x0 = cmd.pos_xy[0], y0 = cmd.pos_xy[1];
                const float x1 = cmd.pos_xy[4], y1 = cmd.pos_xy[5];
                const bool overlaps_interior =
                    (x0 < btn_rc.x + btn_rc.w) && (x1 > btn_rc.x) &&
                    (y0 < btn_rc.y + btn_rc.h) && (y1 > btn_rc.y);
                CHECK_MSG(!overlaps_interior, "Focus frame solid quad overlaps Map017 button interior!");
            }
        }
        const auto& a_cmd = frame.commands.back();
        CHECK(a_cmd.surface == SwitchGamepadOverlay::kOverlaySurfaceId);
        CHECK_MSG(a_cmd.pos_xy[0] >= btn_rc.x + btn_rc.w + 4.0f,
                  "FocusA badge must sit strictly right of Map017 button");
    }

    // Right-edge target (`Time_Morning` at {580, 350, 165, 46}) -> [A] badge flips cleanly LEFT!
    {
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        const rhi::RectF edge_rc{580.0f, 350.0f, 165.0f, 46.0f};
        ui.targets.push_back(MvInteractiveTarget{70, edge_rc, true, true});
        frame.clear();
        ov.append_to_frame(ui, 70, pal, frame, 0);
        CHECK(ov.last_drew_focus_frame());
        const auto& a_cmd = frame.commands.back();
        CHECK(a_cmd.surface == SwitchGamepadOverlay::kOverlaySurfaceId);
        CHECK_MSG(a_cmd.pos_xy[2] <= edge_rc.x - 4.0f,
                  "Right-edge FocusA badge must flip cleanly left of target rect");
        CHECK(a_cmd.pos_xy[0] >= 0.0f && a_cmd.pos_xy[2] <= 745.0f);
    }

    // NormalHub Map026 / Map039: SkillLR shown ONLY when `can_switch_skill_tab` is true!
    // SkillSelectY shown when usable `-14..-10` skill target exists; SkillCastA+CancelB when Sw[25]!
    for (int mid : {26, 39}) {
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = mid;
        ui.hub_shortcuts_active = true;
        ui.gameplay_mode = MvGameplayMode::NormalHub;

        // Sw[359]=ON -> can_switch_skill_tab=false, no skill slots -> 0 badges (never lies!)
        frame.clear();
        ov.append_to_frame(ui, 0, pal, frame, 0);
        CHECK(ov.last_badge_count() == 0u);

        // Usable skill slot `-10` exported -> shows [Y 选技能] (1 badge)
        ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 31.0f}, true, true});
        frame.clear();
        ov.append_to_frame(ui, 0, pal, frame, 0);
        CHECK(ov.last_badge_count() == 1u);

        // can_switch_skill_tab=true + `-10` -> shows [LR 切技能栏] + [Y 选技能] (2 badges)
        ui.can_switch_skill_tab = true;
        frame.clear();
        ov.append_to_frame(ui, 0, pal, frame, 0);
        CHECK(ov.last_badge_count() == 2u);

        // is_skill_following=true -> shows [A 施放] + [B 取消] (2 badges)
        ui.is_skill_following = true;
        ui.can_switch_skill_tab = false;
        frame.clear();
        ov.append_to_frame(ui, 0, pal, frame, 0);
        CHECK(ov.last_badge_count() == 2u);
    }

    // Persistent append-only atlas (#70 P0 & #84):
    // 1. Toggling FocusA ON <-> OFF MUST NOT bump dirty_gen!
    // 2. ALL BadgeKinds + accented variants MUST fit inside 512x256 with ZERO overflow!
    {
        SwitchGamepadOverlay pov;
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.hub_shortcuts_active = true;
        ui.can_switch_skill_tab = true;
        ui.targets.push_back(MvInteractiveTarget{-64, {300.0f, 120.0f, 40.0f, 40.0f}, true, true});

        frame.clear();
        pov.append_to_frame(ui, 0, pal, frame, 0); // HubMenuB + SkillLR
        const std::uint64_t g1 = pov.dirty_gen();
        CHECK(g1 == 1u);
        const auto surf_it = frame.surfaces.find(SwitchGamepadOverlay::kOverlaySurfaceId);
        CHECK(surf_it != frame.surfaces.end());
        CHECK(surf_it->second.width == SwitchGamepadOverlay::kAtlasWidth);
        CHECK(surf_it->second.height == SwitchGamepadOverlay::kAtlasHeight);

        frame.clear();
        pov.append_to_frame(ui, -64, pal, frame, 0); // + FocusA appended
        const std::uint64_t g2 = pov.dirty_gen();
        CHECK(g2 == 2u);

        // Toggle OFF -> ON -> OFF -> ON: zero re-rasterization, zero dirty_gen bump!
        for (int cycle = 0; cycle < 4; ++cycle) {
            frame.clear();
            pov.append_to_frame(ui, (cycle % 2 == 0) ? 0 : -64, pal, frame, 0);
            CHECK(pov.dirty_gen() == g2);
        }

        // Verify 512x256 persistent atlas fits EVERY single BadgeKind + accented variants!
        CHECK_MSG(pov.verify_all_badges_fit_atlas(pal),
                  "Persistent 512x256 atlas overflowed when packing all BadgeKinds!");
        CHECK(!pov.atlas_had_overflow());
        CHECK(pov.cached_slot_count() >= 58u);
    }

    // All 8 non-colliding HUD strip positions (#69 P1-3) + Sw[78] `[B 取消]` (#71 P2-1) +
    // DiaryScreen `[Y 笔记]` Pic #17 gate (#71 P2-2)
    {
        auto rects_overlap = [](const MvDrawCmd& cmd, float rx, float ry, float rw, float rh) {
            const float x0 = cmd.pos_xy[0];
            const float y0 = cmd.pos_xy[1];
            const float x1 = cmd.pos_xy[4];
            const float y1 = cmd.pos_xy[5];
            return (x0 < rx + rw) && (x1 > rx) && (y0 < ry + rh) && (y1 > ry);
        };
        auto check_all_badges_clear = [&](const MvRenderFrame& f, float rx, float ry,
                                          float rw, float rh, const char* label) {
            for (const auto& cmd : f.commands) {
                if (cmd.surface != SwitchGamepadOverlay::kOverlaySurfaceId) continue;
                CHECK_MSG(cmd.pos_xy[0] >= 0.0f && cmd.pos_xy[4] <= 745.0f &&
                              cmd.pos_xy[1] >= 0.0f && cmd.pos_xy[5] <= 400.0f,
                          label);
                CHECK_MSG(!rects_overlap(cmd, rx, ry, rw, rh), label);
            }
        };

        // 1. WaiterServe: bottom-left (8, 376) clears waiter_title, pic#97, and waiter_hold_meals
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 155;
            ui.gameplay_mode = MvGameplayMode::WaiterServe;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);
            check_all_badges_clear(frame, 0.0f, 0.0f, 119.0f, 60.0f, "WaiterServe waiter_title");
            check_all_badges_clear(frame, 0.0f, 340.0f, 745.0f, 26.0f, "WaiterServe pic#97");
            check_all_badges_clear(frame, 253.0f, 340.0f, 492.0f, 60.0f, "WaiterServe hold_meals");
        }
        // 2. SleepDrag: vertical stack at left margin (8, 70) clears Jikan_Glide (0..110, 0..60),
        //    TMMapHpGauge 觉醒值 (120..550, 0..42), and bottom status meters (y>=300)
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 18;
            ui.gameplay_mode = MvGameplayMode::SleepDrag;
            ui.is_picture_drag_active = true;
            ui.has_top_hp_gauge = true;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);
            check_all_badges_clear(frame, 0.0f, 0.0f, 110.0f, 60.0f, "SleepDrag Jikan_Glide");
            check_all_badges_clear(frame, 120.0f, 0.0f, 430.0f, 42.0f, "SleepDrag gaugeT");
            check_all_badges_clear(frame, 0.0f, 300.0f, 200.0f, 100.0f, "SleepDrag bottom meters");
            CHECK(frame.commands[1].pos_xy[1] > frame.commands[0].pos_xy[1]); // Vertical stack
            CHECK(frame.commands[2].pos_xy[1] > frame.commands[1].pos_xy[1]);
        }
        // 3. RingToss: vertical stack (8, 68) clears quoits_title, prize counters, and pegs
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 156;
            ui.gameplay_mode = MvGameplayMode::RingToss;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u);
            check_all_badges_clear(frame, 0.0f, 0.0f, 130.0f, 60.0f, "RingToss quoits_title");
            check_all_badges_clear(frame, 135.0f, 5.0f, 280.0f, 40.0f, "RingToss prizes");
            check_all_badges_clear(frame, 200.0f, 60.0f, 545.0f, 240.0f, "RingToss pegs");
            CHECK(frame.commands[1].pos_xy[1] > frame.commands[0].pos_xy[1]); // Vertical stack
        }
        // 4. ShootingGallery: (205, 376) clears pic#48 timer, shooting_board, and bottom targets
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 157;
            ui.gameplay_mode = MvGameplayMode::ShootingGallery;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u);
            check_all_badges_clear(frame, 200.0f, 5.0f, 90.0f, 30.0f, "Shooting timer");
            check_all_badges_clear(frame, 0.0f, 200.0f, 196.0f, 200.0f, "Shooting board");
            check_all_badges_clear(frame, 200.0f, 235.0f, 545.0f, 100.0f, "Shooting targets");
        }
        // 5. DiaryScreen: vertical stack (8, 70) clears Jikan_Diary, pic#18, and diary page;
        //    [Y 笔记] gated on Pic #17 present in ui.targets!
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 4;
            ui.gameplay_mode = MvGameplayMode::DiaryScreen;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u); // No Pic #17 -> no [Y 笔记]
            check_all_badges_clear(frame, 0.0f, 0.0f, 120.0f, 60.0f, "Diary Jikan_Diary");
            check_all_badges_clear(frame, 128.0f, 15.0f, 256.0f, 24.0f, "Diary pic#18");
            check_all_badges_clear(frame, 162.0f, 60.0f, 583.0f, 340.0f, "Diary page");

            ui.targets.push_back(MvInteractiveTarget{17, {650.0f, 20.0f, 40.0f, 30.0f}, true, true});
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u); // Pic #17 present -> shows [Y 笔记]
            CHECK(frame.commands[2].pos_xy[1] > frame.commands[1].pos_xy[1]);
        }
        // 6. HSceneGauge:
        //    (a) Sw[78] position swap shows ONLY [A 确认] + [B 取消] (2 badges), even if can_manual_cum=true
        //    (b) `can_manual_cum` strictly gates [X 射精] (`BadgeKind::HSceneCumX`):
        //        - can_manual_cum=false -> 4 badges (ZR + ZL + LR + Y, NO HSceneCumX)
        //        - can_manual_cum=true  -> 5 badges (ZR + ZL + X + LR + Y), splits around Modelsoundsensor
        //          & shifts cleanly to y=46 when gaugeT (0..42) is visible
        //    (c) Sw[25] skill-following:
        //        - can_manual_cum=false -> 4 badges (ZR + ZL + [A 施放] + [B 取消], NO HSceneCumX)
        //        - can_manual_cum=true  -> 5 badges (ZR + ZL + X + [A 施放] + [B 取消]), zero collision
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 26;
            ui.gameplay_mode = MvGameplayMode::HSceneGauge;
            ui.is_position_swap = true;
            ui.can_switch_skill_tab = false;
            ui.can_manual_cum = true;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u); // ONLY [A 确认] + [B 取消]!
            check_all_badges_clear(frame, 350.0f, 5.0f, 75.0f, 46.0f, "HScene swap sensor");

            // Minimal HScene (no skill tab / no skill slots): can_manual_cum toggles 2 <-> 3 badges
            ui.is_position_swap = false;
            ui.can_manual_cum = false;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u); // ZR + ZL only (HSceneCumX hidden!)

            ui.can_manual_cum = true;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u); // ZR + ZL + X (HSceneCumX shown!)

            // Full HScene with LR + Y: can_manual_cum=false -> 4 badges, can_manual_cum=true -> 5 badges
            ui.can_switch_skill_tab = true;
            ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 31.0f}, true, true});
            ui.can_manual_cum = false;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 4u); // ZR + ZL + LR + Y (HSceneCumX hidden!)
            check_all_badges_clear(frame, 0.0f, 0.0f, 165.0f, 60.0f, "HScene no-cum Jikan");
            check_all_badges_clear(frame, 350.0f, 5.0f, 75.0f, 46.0f, "HScene no-cum Modelsoundsensor");
            check_all_badges_clear(frame, 635.0f, 0.0f, 110.0f, 40.0f, "HScene no-cum Chronus");

            ui.can_manual_cum = true;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 5u); // ZR + ZL + X + LR + Y (HSceneCumX shown!)
            check_all_badges_clear(frame, 0.0f, 0.0f, 165.0f, 60.0f, "HScene Jikan");
            check_all_badges_clear(frame, 350.0f, 5.0f, 75.0f, 46.0f, "HScene Modelsoundsensor");
            check_all_badges_clear(frame, 635.0f, 0.0f, 110.0f, 40.0f, "HScene Chronus");

            ui.has_top_hp_gauge = true;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 5u);
            check_all_badges_clear(frame, 200.0f, 0.0f, 350.0f, 42.0f, "HScene gaugeT");
            check_all_badges_clear(frame, 350.0f, 5.0f, 75.0f, 46.0f, "HScene sensor+gaugeT");

            // Sw[25] skill-following: can_manual_cum=false -> 4 badges, can_manual_cum=true -> 5 badges
            ui.is_skill_following = true;
            ui.can_switch_skill_tab = false;
            ui.can_manual_cum = false;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 4u); // ZR + ZL + SkillCastA + CancelB (HSceneCumX hidden!)
            check_all_badges_clear(frame, 200.0f, 0.0f, 350.0f, 42.0f, "HScene follow no-cum gaugeT");
            check_all_badges_clear(frame, 350.0f, 5.0f, 75.0f, 46.0f, "HScene follow no-cum sensor");

            ui.can_manual_cum = true;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 5u); // ZR + ZL + X + SkillCastA + CancelB
            check_all_badges_clear(frame, 200.0f, 0.0f, 350.0f, 42.0f, "HScene follow gaugeT");
            check_all_badges_clear(frame, 350.0f, 5.0f, 75.0f, 46.0f, "HScene follow sensor");
        }
        // 7. NormalHub (Map010) with has_top_hp_gauge: shifts cleanly to y=46 clearing gaugeT (0..42)
        //    and fits all 3 badges ([B 菜单] + [LR 切技能栏] + [Y 选技能])!
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = MvGameplayMode::NormalHub;
            ui.hub_shortcuts_active = true;
            ui.has_top_hp_gauge = true;
            ui.can_switch_skill_tab = true;
            ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 31.0f}, true, true});
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);
            check_all_badges_clear(frame, 0.0f, 0.0f, 165.0f, 60.0f, "NormalHub Jikan");
            check_all_badges_clear(frame, 200.0f, 0.0f, 350.0f, 42.0f, "NormalHub gaugeT");
            check_all_badges_clear(frame, 0.0f, 350.0f, 415.0f, 50.0f, "NormalHub skillholder");
            check_all_badges_clear(frame, 575.0f, 350.0f, 170.0f, 50.0f, "NormalHub Time_*");
        }
        // 8. MenkoMaint: (210, 6) clears pic#15 ◆改造拍拍卡 (95..195, 10..34)
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 150;
            ui.gameplay_mode = MvGameplayMode::MenkoMaint;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);
            check_all_badges_clear(frame, 95.0f, 10.0f, 100.0f, 24.0f, "MenkoMaint pic#15");
        }
    }

    // Placement candidate hints (Sw[78] & Sw[1636]) + Sw[1636] [A 确认][B 取消] strip parity
    {
        auto has_fill_covering = [](const MvRenderFrame& f, const rhi::RectF& rc,
                                    const rhi::Color4& fill_col) {
            for (const auto& cmd : f.commands) {
                if (!cmd.is_solid || cmd.color.pack_abgr() != fill_col.pack_abgr()) continue;
                const float x0 = cmd.pos_xy[0], y0 = cmd.pos_xy[1];
                const float x1 = cmd.pos_xy[4], y1 = cmd.pos_xy[5];
                if (std::fabs(x0 - rc.x) <= 2.0f && std::fabs(y0 - rc.y) <= 2.0f &&
                    std::fabs(x1 - (rc.x + rc.w)) <= 2.0f &&
                    std::fabs(y1 - (rc.y + rc.h)) <= 2.0f) {
                    return true;
                }
            }
            return false;
        };

        // 1. Sw[78] multi-spot HSceneGauge: non-focused <= -100 spots get pale-blue hints;
        //    focused spot gets warm-gold focus frame + [A] ONLY (no pale-blue fill!); non-spot ignored.
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = MvGameplayMode::HSceneGauge;
            ui.is_position_swap = true;
            const rhi::RectF r0{120.0f, 150.0f, 70.0f, 60.0f};
            const rhi::RectF r1{280.0f, 150.0f, 70.0f, 60.0f};
            const rhi::RectF r2{440.0f, 150.0f, 70.0f, 60.0f};
            ui.targets.push_back(MvInteractiveTarget{-100, r0, true, true});
            ui.targets.push_back(MvInteractiveTarget{-101, r1, true, true});
            ui.targets.push_back(MvInteractiveTarget{-102, r2, true, true});
            ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 31.0f}, true, true});
            ui.targets.push_back(MvInteractiveTarget{31, {560.0f, 140.0f, 60.0f, 80.0f}, true, true});

            frame.clear();
            ov.append_to_frame(ui, -100, pal, frame, 0);
            CHECK(ov.last_candidate_hint_count() == 2u);
            CHECK(ov.last_drew_focus_frame());
            CHECK(ov.last_badge_count() == 3u); // ConfirmA + HSceneCancelB + FocusA
            CHECK(!has_fill_covering(frame, r0, pal.position_hint_fill));
            CHECK(has_fill_covering(frame, r1, pal.position_hint_fill));
            CHECK(has_fill_covering(frame, r2, pal.position_hint_fill));
        }

        // 2. Sw[1636] Call Heroine in NormalHub: [A 确认][B 取消] + pale-blue hints + focus frame
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = MvGameplayMode::NormalHub;
            ui.is_picture_input_disabled = true;
            ui.is_parallel_selector_active = true;
            ui.is_call_heroine_placement = true;
            const rhi::RectF r0{100.0f, 180.0f, 64.0f, 54.0f};
            const rhi::RectF r1{260.0f, 180.0f, 64.0f, 54.0f};
            const rhi::RectF r2{420.0f, 180.0f, 64.0f, 54.0f};
            ui.targets.push_back(MvInteractiveTarget{-100, r0, true, true});
            ui.targets.push_back(MvInteractiveTarget{-101, r1, true, true});
            ui.targets.push_back(MvInteractiveTarget{-102, r2, true, true});

            // Unfocused -> 2 top strip badges ([A 确认] + [B 取消]) and 3 pale-blue candidate hints
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u);
            CHECK(!ov.last_drew_focus_frame());
            CHECK(ov.last_candidate_hint_count() == 3u);

            // Focused on -101 -> 3 badges ([A 确认] + [B 取消] + FocusA) and 2 pale-blue hints
            frame.clear();
            ov.append_to_frame(ui, -101, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);
            CHECK(ov.last_drew_focus_frame());
            CHECK(ov.last_candidate_hint_count() == 2u);
            CHECK(has_fill_covering(frame, r0, pal.position_hint_fill));
            CHECK(!has_fill_covering(frame, r1, pal.position_hint_fill));
            CHECK(has_fill_covering(frame, r2, pal.position_hint_fill));

            // Other parallel selectors (Sw[1158] etc., !is_call_heroine_placement) stay 1 badge & 0 hints
            ui.is_call_heroine_placement = false;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 1u);
            CHECK(ov.last_candidate_hint_count() == 0u);
        }
    }

    std::printf("[TEST] SwitchGamepadOverlay (persistent atlas + 8 HUD strips + Sw[78]/Sw[1636] hints) OK\n");
}

// ---------------------------------------------------------------------------
// 3A. Territory B UX fixes (#219): 1-press B from focused targets/Sw[25], ZL dismiss,
//     X Menko, Y empty-tab no-op, neutral (0,0), and all 5 HUD anti-flicker + HubMenkoX
// ---------------------------------------------------------------------------
void test_ux_b_zl_x_y_and_hud_anti_flicker() {
    SwitchInputFusion fusion;
    std::vector<MvInputEvent> evs;
    const float dt = 1.0f / 60.0f;

    auto find_ev_pos = [](const std::vector<MvInputEvent>& v, MvInputEventKind k, int btn,
                          float& ox, float& oy) -> bool {
        for (const auto& e : v) {
            if (e.kind == k && e.button == btn) {
                ox = e.x;
                oy = e.y;
                return true;
            }
        }
        return false;
    };

    // 1. 1-press Btn::B in NormalHub from focused door (-100), arrow (-64), Pic #50, and
    //    heroine Pic #21 (can_menko_challenge=false AND true): ALWAYS clears focus immediately,
    //    moves to (0,0) with 2f hover settle (+ hover CE wait), and fires MouseDown(2) at (0,0)!
    {
        struct Case {
            int id;
            rhi::RectF rc;
            bool menko;
            bool has_rc;
        };
        const Case cases[] = {
            {-100, {305.0f, 120.0f, 50.0f, 100.0f}, false, false}, // 前往客厅 door
            {-64,  {171.0f, 237.0f, 23.0f, 15.0f},  false, false}, // floating arrow
            {50,   {40.0f,  310.0f, 52.0f, 52.0f},  false, false}, // Call button
            {21,   {340.0f, 120.0f, 80.0f, 160.0f}, false, false}, // Heroine Sw[622]=OFF
            {21,   {340.0f, 120.0f, 80.0f, 160.0f}, true,  true},  // Heroine Sw[622]=ON (B MUST open menu, NOT Menko!)
        };
        for (const Case& c : cases) {
            fusion.reset();
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = MvGameplayMode::NormalHub;
            ui.hub_shortcuts_active = true;
            ui.can_switch_skill_tab = true;
            ui.can_menko_challenge = c.menko;
            ui.targets.push_back(MvInteractiveTarget{c.id, c.rc, true, true, false, 0.0f, 0.0f, c.has_rc});

            platform::InputFrame in{};
            in.buttons_down = Btn::Right;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(fusion.focused_target_id() == c.id);

            // Tick 0: Btn::B clears focus immediately and sends MouseMove(0,0) ONLY
            in = {};
            in.buttons_down = Btn::B;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(fusion.focused_target_id() == 0);
            CHECK(!fusion.pointer_visible());
            CHECK(fusion.pointer_x() == 0.0f && fusion.pointer_y() == 0.0f);
            CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
                  evs[0].x == 0.0f && evs[0].y == 0.0f);
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

            // Duplicate mid-flight B on tick 1 MUST NOT fire early!
            in = {};
            in.buttons_down = Btn::B;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(evs.empty());

            // Tick 2 while CE0011 is still running -> waits cleanly!
            ui.is_hover_event_running = true;
            in = {};
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(evs.empty());

            // Tick 3: CE0011 finished -> MouseDown(2) at exact neutral (0,0)!
            ui.is_hover_event_running = false;
            fusion.update(dt, in, make_ctx(ui), evs);
            float mx = -1.0f, my = -1.0f;
            CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 2, mx, my));
            CHECK(mx == 0.0f && my == 0.0f);
            CHECK(!has_ev(evs, MvInputEventKind::MouseUp, 2));

            // Tick 4: MouseUp(2) at (0,0)
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(find_ev_pos(evs, MvInputEventKind::MouseUp, 2, mx, my));
            CHECK(mx == 0.0f && my == 0.0f);

            // Already unfocused & settled at (0,0) -> next B fires in 0 frames at (0,0)!
            in = {};
            in.buttons_down = Btn::B;
            fusion.update(dt, in, make_ctx(ui), evs);
            CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 2, mx, my));
            CHECK(mx == 0.0f && my == 0.0f);
            CHECK(has_ev(evs, MvInputEventKind::MouseUp, 2));
        }
    }

    // 2. Sw[25] (`is_skill_following`) auto-snapped onto heroine in BOTH NormalHub (#21) AND
    //    HSceneGauge (#31, even with ZR held!) -> 1-press B clears focus & neutral-right-clicks (0,0)!
    {
        // NormalHub Sw[25]
        fusion.reset();
        MvUiInputState hub{};
        hub.is_map_scene = true;
        hub.map_id = 10;
        hub.gameplay_mode = MvGameplayMode::NormalHub;
        hub.hub_shortcuts_active = true;
        hub.is_skill_following = true;
        hub.targets.push_back(MvInteractiveTarget{21, {340.0f, 120.0f, 80.0f, 160.0f}, true, true});
        platform::InputFrame idle{};
        fusion.update(dt, idle, make_ctx(hub), evs);
        CHECK(fusion.focused_target_id() == 21);

        platform::InputFrame b{};
        b.buttons_down = Btn::B;
        fusion.update(dt, b, make_ctx(hub), evs);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);
        fusion.update(dt, idle, make_ctx(hub), evs); // hover 1
        CHECK(evs.empty());
        fusion.update(dt, idle, make_ctx(hub), evs); // hover 2 -> MouseDown(2) at (0,0)
        float mx = -1.0f, my = -1.0f;
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 2, mx, my));
        CHECK(mx == 0.0f && my == 0.0f);
        fusion.update(dt, idle, make_ctx(hub), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 2));

        // HSceneGauge Sw[25] auto-snapped to #31 (even while ZR stays held!)
        fusion.reset();
        MvUiInputState hs{};
        hs.is_map_scene = true;
        hs.map_id = 26;
        hs.gameplay_mode = MvGameplayMode::HSceneGauge;
        hs.is_skill_following = true;
        hs.targets.push_back(MvInteractiveTarget{31, {320.0f, 120.0f, 140.0f, 180.0f}, true, true});
        fusion.update(dt, idle, make_ctx(hs), evs);
        CHECK(fusion.focused_target_id() == 31);

        platform::InputFrame b_zr{};
        b_zr.buttons_down = Btn::B;
        b_zr.buttons_held = Btn::ZR;
        fusion.update(dt, b_zr, make_ctx(hs), evs);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(fusion.pointer_x() == 0.0f && fusion.pointer_y() == 0.0f);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        platform::InputFrame hold_zr{};
        hold_zr.buttons_held = Btn::ZR;
        fusion.update(dt, hold_zr, make_ctx(hs), evs); // hover 1 (ZR held MUST NOT cancel button=2!)
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));
        fusion.update(dt, hold_zr, make_ctx(hs), evs); // hover 2 -> MouseDown(2) at (0,0)!
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 2, mx, my));
        CHECK(mx == 0.0f && my == 0.0f);
        fusion.update(dt, hold_zr, make_ctx(hs), evs);
        CHECK(has_ev(evs, MvInputEventKind::MouseUp, 2));
    }

    // 3. Pure focus dismiss (`Btn::ZL`) in NormalHub: clears focus / pointer / pending_snap_hover
    //    and emits MouseMove(0,0) with ZERO right-click; no-op when already unfocused!
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.hub_shortcuts_active = true;
        ui.targets.push_back(MvInteractiveTarget{-100, {305.0f, 120.0f, 50.0f, 100.0f}, true, true});

        // Unfocused ZL -> no-op
        platform::InputFrame zl{};
        zl.buttons_down = Btn::ZL;
        fusion.update(dt, zl, make_ctx(ui), evs);
        CHECK(evs.empty());

        // Focus door -100 -> ZL clears focus & emits ONLY MouseMove(0,0) (NO MouseDown(2)!)
        platform::InputFrame r{};
        r.buttons_down = Btn::Right;
        fusion.update(dt, r, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -100);

        fusion.update(dt, zl, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(!fusion.pointer_visible());
        CHECK(fusion.pointer_x() == 0.0f && fusion.pointer_y() == 0.0f);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        // Stick visible pointer -> ZL hides pointer & parks at (0,0) without right-click
        platform::InputFrame st{};
        st.stick_lx = 1.0f;
        fusion.update(dt, st, make_ctx(ui), evs);
        CHECK(fusion.pointer_visible());

        fusion.update(dt, zl, make_ctx(ui), evs);
        CHECK(!fusion.pointer_visible());
        CHECK(fusion.focused_target_id() == 0);
        CHECK(evs.size() == 1u && evs[0].kind == MvInputEventKind::MouseMove &&
              evs[0].x == 0.0f && evs[0].y == 0.0f);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));
    }

    // 4. Dedicated Menko challenge (`Btn::X`) in NormalHub: ONLY fires when
    //    can_menko_challenge && focused id in [20..25] && has_right_click!
    {
        fusion.reset();
        MvUiInputState ui{};
        ui.is_map_scene = true;
        ui.map_id = 10;
        ui.gameplay_mode = MvGameplayMode::NormalHub;
        ui.hub_shortcuts_active = true;
        ui.can_menko_challenge = true;
        ui.targets.push_back(MvInteractiveTarget{21, {440.0f, 120.0f, 80.0f, 160.0f}, true, true, false, 0.0f, 0.0f, true});
        ui.targets.push_back(MvInteractiveTarget{-100, {100.0f, 120.0f, 50.0f, 100.0f}, true, true, false, 0.0f, 0.0f, false});

        // Unfocused X -> no-op
        platform::InputFrame x{};
        x.buttons_down = Btn::X;
        fusion.update(dt, x, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        // Focus heroine #21 -> X fires right-click AT #21 (480, 200)!
        platform::InputFrame r{};
        r.buttons_down = Btn::Right;
        fusion.update(dt, r, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == 21);

        fusion.update(dt, x, make_ctx(ui), evs);
        float mx = -1.0f, my = -1.0f;
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 2, mx, my));
        CHECK(std::fabs(mx - 480.0f) < 1.0f && std::fabs(my - 200.0f) < 1.0f);

        // can_menko_challenge=false -> X is a no-op!
        ui.can_menko_challenge = false;
        fusion.update(dt, x, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        // has_right_click=false even when can_menko_challenge=true -> X is a no-op!
        ui.can_menko_challenge = true;
        ui.targets[0].has_right_click = false;
        fusion.update(dt, x, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));

        // Focused on door -100 -> X is a no-op!
        ui.targets[0].has_right_click = true;
        platform::InputFrame l{};
        l.buttons_down = Btn::Left;
        fusion.update(dt, l, make_ctx(ui), evs);
        CHECK(fusion.focused_target_id() == -100);
        platform::InputFrame idle{};
        fusion.update(dt, idle, make_ctx(ui), evs);
        fusion.update(dt, x, make_ctx(ui), evs);
        CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));
    }

    // 5. Bug 3A: Btn::Y on empty skill tab in NormalHub (Map010 OR can_switch_skill_tab) is a no-op!
    {
        for (int c = 0; c < 3; ++c) {
            fusion.reset();
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.gameplay_mode = MvGameplayMode::NormalHub;
            ui.hub_shortcuts_active = true;
            ui.map_id = (c < 2) ? 10 : 26;
            ui.can_switch_skill_tab = (c != 1);
            platform::InputFrame y{};
            y.buttons_down = Btn::Y;
            fusion.update(dt, y, make_ctx(ui), evs);
            CHECK(!has_ev(evs, MvInputEventKind::MouseDown, 2));
        }
    }

    // 6. Neutral (0,0) right-click / parking in RightPanelPage1/2, CameraAim, and CallHeroine
    {
        for (MvGameplayMode m : {MvGameplayMode::RightPanelPage1, MvGameplayMode::RightPanelPage2,
                                 MvGameplayMode::CameraAim}) {
            fusion.reset();
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = m;
            platform::InputFrame b{};
            b.buttons_down = Btn::B;
            fusion.update(dt, b, make_ctx(ui), evs);
            float mx = -1.0f, my = -1.0f;
            CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 2, mx, my));
            CHECK(mx == 0.0f && my == 0.0f);
            CHECK(fusion.pointer_x() == 0.0f && fusion.pointer_y() == 0.0f);
        }

        // CallHeroine (Sw[1636]) neutral (0,0) B cancel
        fusion.reset();
        MvUiInputState call_ui{};
        call_ui.is_map_scene = true;
        call_ui.map_id = 10;
        call_ui.gameplay_mode = MvGameplayMode::NormalHub;
        call_ui.is_call_heroine_placement = true;
        call_ui.is_parallel_selector_active = true;
        call_ui.is_picture_input_disabled = true;
        call_ui.targets.push_back(MvInteractiveTarget{-100, {320.0f, 180.0f, 80.0f, 60.0f}, true, true});
        platform::InputFrame b{};
        b.buttons_down = Btn::B;
        fusion.update(dt, b, make_ctx(call_ui), evs);
        float mx = -1.0f, my = -1.0f;
        CHECK(find_ev_pos(evs, MvInputEventKind::MouseDown, 2, mx, my));
        CHECK(mx == 0.0f && my == 0.0f);
        CHECK(fusion.focused_target_id() == 0);
        CHECK(fusion.pointer_x() == 0.0f && fusion.pointer_y() == 0.0f);
    }

    // 7. SwitchGamepadOverlay: ALL 5 HUD anti-flicker triggers + BadgeKind::HubMenkoX!
    {
        const ui::ThemePalette pal = ui::ThemePalette::dark();
        SwitchGamepadOverlay ov;
        MvRenderFrame frame;

        // 7a. Flicker #5: CE0076 / CE0424 event startup 2f window (map_id=10, Sw[1]=OFF, Sw[7]=OFF)
        //     -> MUST emit 0 strip badges (NO orphan [B 菜单] flash!)
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = MvGameplayMode::NormalHub;
            ui.hub_shortcuts_active = false;
            ui.is_picture_input_disabled = false;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 0u);
        }

        // 7b. Flicker #2 & #3: RightPanelPage2 close (5f) & room walk EV018 (7-9f) transient reload
        //     (`hub_shortcuts_active=true && is_picture_input_disabled=true && is_hub_transient_reload=true`)
        //     MUST hold [B 菜单] + [LR 切技能栏] steady even when targets is empty!
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = MvGameplayMode::NormalHub;
            ui.hub_shortcuts_active = true;
            ui.can_switch_skill_tab = true;
            ui.is_picture_input_disabled = true;
            ui.is_hub_transient_reload = true;
            // targets empty -> still draws 2 steady strip badges!
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u);

            // With skill slot present -> all 3 badges steady!
            ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 32.0f}, true, true});
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);

            // Non-reload Sw[7]=ON (true cutscene lock) -> hides cleanly (0 badges)!
            ui.is_hub_transient_reload = false;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 0u);
        }

        // 7c. Flicker #1: L/R skill tab switch +0 hold in BOTH NormalHub AND HSceneGauge,
        //     plus clean +1 hide when destination tab is truly empty, plus reset on non-hub mode!
        {
            // NormalHub
            ov.reset();
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = MvGameplayMode::NormalHub;
            ui.hub_shortcuts_active = true;
            ui.can_switch_skill_tab = true;
            ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 32.0f}, true, true});
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u); // [B] [LR] [Y]

            // Frame +0: CE0120 running, targets temporarily cleared -> holds [Y] steady (3 badges)!
            ui.targets.clear();
            ui.is_skill_tab_switching = true;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);

            // Frame +1 (populated destination tab): stays 3 badges!
            ui.is_skill_tab_switching = false;
            ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 32.0f}, true, true});
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);

            // Next switch to truly empty destination tab: +0 holds 3, +1 cleanly drops to 2!
            ui.targets.clear();
            ui.is_skill_tab_switching = true;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);

            ui.is_skill_tab_switching = false;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u); // Cleanly hides [Y]!

            // Switching from an empty tab MUST NOT falsely flash [Y] on +0!
            ui.is_skill_tab_switching = true;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u);

            // HSceneGauge: same +0 hold & +1 empty-tab hide!
            ov.reset();
            MvUiInputState hs{};
            hs.is_map_scene = true;
            hs.map_id = 26;
            hs.gameplay_mode = MvGameplayMode::HSceneGauge;
            hs.can_switch_skill_tab = true;
            hs.can_manual_cum = false;
            hs.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 32.0f}, true, true});
            frame.clear();
            ov.append_to_frame(hs, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 4u); // [ZR] [ZL] [LR] [Y]

            hs.targets.clear();
            hs.is_skill_tab_switching = true;
            frame.clear();
            ov.append_to_frame(hs, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 4u); // Holds [Y] steady on +0!

            hs.is_skill_tab_switching = false;
            frame.clear();
            ov.append_to_frame(hs, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u); // Cleanly hides [Y] on +1 empty tab!

            // Mode transition resets last_had_skill_slot_ so stale hold cannot leak across modes
            hs.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 32.0f}, true, true});
            frame.clear();
            ov.append_to_frame(hs, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 4u);
            MvUiInputState rp{};
            rp.is_map_scene = true;
            rp.map_id = 10;
            rp.gameplay_mode = MvGameplayMode::RightPanelPage1;
            frame.clear();
            ov.append_to_frame(rp, 0, pal, frame, 0);
            hs.targets.clear();
            hs.is_skill_tab_switching = true;
            frame.clear();
            ov.append_to_frame(hs, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u); // No stale hold!
        }

        // 7d. Flicker #4: non-blocking closing ambient EMW keeps HUD steady
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = MvGameplayMode::NormalHub;
            ui.hub_shortcuts_active = true;
            ui.can_switch_skill_tab = true;
            ui.is_message_busy = false;
            ui.has_blocking_message_window = false;
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 2u);
        }

        // 7e. Contextual Menko badge (`BadgeKind::HubMenkoX`, `[X 拍拍卡]`):
        //     Shown ONLY when can_menko_challenge && focused_target_id in [20..25] && has_right_click!
        {
            MvUiInputState ui{};
            ui.is_map_scene = true;
            ui.map_id = 10;
            ui.gameplay_mode = MvGameplayMode::NormalHub;
            ui.hub_shortcuts_active = true;
            ui.can_switch_skill_tab = true;
            ui.can_menko_challenge = true;
            ui.targets.push_back(MvInteractiveTarget{-10, {179.0f, 363.0f, 32.0f, 32.0f}, true, true});
            ui.targets.push_back(MvInteractiveTarget{21, {340.0f, 120.0f, 80.0f, 160.0f}, true, true, false, 0.0f, 0.0f, true});
            ui.targets.push_back(MvInteractiveTarget{-100, {305.0f, 120.0f, 50.0f, 100.0f}, true, true, false, 0.0f, 0.0f, false});

            // Unfocused -> 3 strip badges (NO HubMenkoX)
            frame.clear();
            ov.append_to_frame(ui, 0, pal, frame, 0);
            CHECK(ov.last_badge_count() == 3u);

            // Focused on door -100 -> 3 strip + FocusA = 4 (NO HubMenkoX)
            frame.clear();
            ov.append_to_frame(ui, -100, pal, frame, 0);
            CHECK(ov.last_badge_count() == 4u);

            // Focused on heroine #21 with can_menko_challenge && has_right_click -> 4 strip + FocusA = 5!
            frame.clear();
            ov.append_to_frame(ui, 21, pal, frame, 0);
            CHECK(ov.last_badge_count() == 5u);
            // Verify all strip badges fit cleanly within [175..575]
            for (const auto& cmd : frame.commands) {
                if (cmd.surface == SwitchGamepadOverlay::kOverlaySurfaceId && cmd.pos_xy[1] < 40.0f) {
                    CHECK(cmd.pos_xy[0] >= 170.0f && cmd.pos_xy[4] <= 575.0f);
                }
            }

            // Heroine #21 with has_right_click=false -> NO HubMenkoX (3 strip + FocusA = 4)
            ui.targets[1].has_right_click = false;
            frame.clear();
            ov.append_to_frame(ui, 21, pal, frame, 0);
            CHECK(ov.last_badge_count() == 4u);

            // can_menko_challenge=false -> NO HubMenkoX (3 strip + FocusA = 4)
            ui.targets[1].has_right_click = true;
            ui.can_menko_challenge = false;
            frame.clear();
            ov.append_to_frame(ui, 21, pal, frame, 0);
            CHECK(ov.last_badge_count() == 4u);

            // Verify 512x256 persistent atlas still fits ALL 51 BadgeKinds + 8 accented = 59 slots!
            CHECK(ov.verify_all_badges_fit_atlas(pal));
            CHECK(!ov.atlas_had_overflow());
            CHECK(ov.cached_slot_count() == 59u);
        }
    }

    std::printf("[TEST] Territory B UX fixes (1-press B/Sw[25], ZL, X Menko, Y empty, (0,0), 5 HUD flickers + HubMenkoX) OK\n");
}

// ---------------------------------------------------------------------------
// 3B. AppletLifecycle scoped CPU boost unit tests (idempotency, focus/RAM/shutdown guards)
// ---------------------------------------------------------------------------
void test_applet_lifecycle_cpu_boost() {
    platform::AppletLifecycle lc;
    CHECK(!lc.is_initialized());
    CHECK(!lc.is_cpu_boost_active());

    // Uninitialized lifecycle refuses to enable boost
    lc.set_cpu_boost(true);
    CHECK(!lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_enable_count() == 0u);
    CHECK(lc.cpu_boost_disable_count() == 0u);

    CHECK(lc.init());
    CHECK(!lc.is_cpu_boost_active());

    // Idempotent enable/disable
    lc.set_cpu_boost(true);
    CHECK(lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_enable_count() == 1u);
    lc.set_cpu_boost(true);
    CHECK(lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_enable_count() == 1u);

    lc.set_cpu_boost(false);
    CHECK(!lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_disable_count() == 1u);
    lc.set_cpu_boost(false);
    CHECK(!lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_disable_count() == 1u);

    // Focus-loss auto-disables and refuses re-enable while unfocused
    lc.set_cpu_boost(true);
    CHECK(lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_enable_count() == 2u);
    lc.set_host_focused(false);
    CHECK(!lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_disable_count() == 2u);
    lc.set_cpu_boost(true);
    CHECK(!lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_enable_count() == 2u);
    lc.set_host_focused(true);
    CHECK(!lc.is_cpu_boost_active());

    // Non-Full-RAM (Applet) mode auto-disables and refuses enable
    lc.set_cpu_boost(true);
    CHECK(lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_enable_count() == 3u);
    lc.set_host_full_ram_mode(false);
    CHECK(!lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_disable_count() == 3u);
    lc.set_cpu_boost(true);
    CHECK(!lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_enable_count() == 3u);
    lc.set_host_full_ram_mode(true);

    // shutdown() unconditionally drops active boost and prevents re-enable
    lc.set_cpu_boost(true);
    CHECK(lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_enable_count() == 4u);
    lc.shutdown();
    CHECK(!lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_disable_count() == 4u);
    lc.set_cpu_boost(true);
    CHECK(!lc.is_cpu_boost_active());
    CHECK(lc.cpu_boost_enable_count() == 4u);
    lc.shutdown();
    CHECK(lc.cpu_boost_disable_count() == 4u);

    std::printf("[TEST] AppletLifecycle scoped CPU boost (idempotent + focus/RAM/shutdown) OK\n");
}

// ---------------------------------------------------------------------------
// 4. WinterApp missing-data screen + viewport/suspend/1x-query + real-asset soak
// ---------------------------------------------------------------------------
void test_winter_app_missing_data_and_soak() {
    // 4-0. Handheld 1280x720 & Docked 1920x1080 aspect-fit viewport mapping (#68 P0)
    {
        const rhi::ViewportRect hh = WinterApp::touch_viewport_logical();
        CHECK(hh == (rhi::ViewportRect{0, 16, 1280, 688}));
        const rhi::ViewportRect dk = rhi::compute_aspect_fit_viewport(
            1920, 1080, static_cast<float>(kMvLogicalW), static_cast<float>(kMvLogicalH));
        CHECK(dk == (rhi::ViewportRect{0, 24, 1920, 1032}));

        float cx = 0.0f, cy = 0.0f;
        // Right 43% and bottom 44% of handheld 1280x720 MUST map cleanly into 745x400!
        CHECK(rhi::map_screen_to_canvas(hh, static_cast<float>(kMvLogicalW),
                                        static_cast<float>(kMvLogicalH), 1152.0f, 635.2f, cx, cy));
        CHECK(std::fabs(cx - 670.5f) < 1.0f && std::fabs(cy - 360.0f) < 1.0f);
        // Top and bottom 16px black letterbox bars MUST be rejected
        CHECK(!rhi::map_screen_to_canvas(hh, static_cast<float>(kMvLogicalW),
                                         static_cast<float>(kMvLogicalH), 640.0f, 5.0f, cx, cy));
        CHECK(!rhi::map_screen_to_canvas(hh, static_cast<float>(kMvLogicalW),
                                         static_cast<float>(kMvLogicalH), 640.0f, 710.0f, cx, cy));
    }

    // 4a. Missing-data fallback renders cleanly and exits on Plus
    {
        TempDir empty("empty_data");
        WinterApp app;
        WinterAppOptions opts{};
        opts.data_dir_override = empty.path.string();
        opts.save_dir_override = (empty.path / "save").string();
        opts.enable_usb_telemetry = false;
        std::string err;
        CHECK(app.init(opts, err));
        CHECK(app.is_initialized());
        CHECK(!app.has_game_data());
        // Missing-data screen must immediately drop cold-boot boost!
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.lifecycle().cpu_boost_enable_count() == 1u);
        CHECK(app.lifecycle().cpu_boost_disable_count() == 1u);

        platform::InputFrame idle{};
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.rendered_frames() == 1u);
        CHECK(!app.lifecycle().is_cpu_boost_active());

        platform::InputFrame exit_in{};
        exit_in.buttons_down = Btn::Plus;
        CHECK(!app.tick_once(1.0f / 60.0f, exit_in));
        app.shutdown();
        CHECK(app.last_shutdown_live_textures() == 0u);
    }

    // 4b. Real-asset WinterApp integration + real Map034/Map036/Map018 + ONX1 [PERF] + 2,500f soak
    const fs::path sample = fs::path(WINTER_SOURCE_DIR) / "\xE6\xA0\xB7\xE6\x9C\xAC" / "clean_v104";
    if (!fs::is_regular_file(sample / "data" / "System.json")) {
        std::printf("[TEST] Skipping real-asset WinterApp soak (clean_v104 absent)\n");
        return;
    }

    TempDir tmp("real_soak");
    UsbTelemetry::instance().reset_for_test();

    WinterApp app;
    WinterAppOptions opts{};
    opts.data_dir_override = sample.string();
    const fs::path overrides =
        fs::path(WINTER_SOURCE_DIR) / "\xE6\xA0\xB7\xE6\x9C\xAC" / "switch_overrides";
    if (fs::is_directory(overrides)) {
        opts.override_dir_override = overrides.string();
    }
    opts.save_dir_override = (tmp.path / "save").string();
    opts.error_log_override = (tmp.path / "last_error.log").string();
    opts.enable_usb_telemetry = true;

    std::string err;
    CHECK_MSG(app.init(opts, err), err);
    CHECK(app.has_game_data());
    // Cold-boot boost stays armed ('B') through Scene_Boot until Map017 finishes initial fade/init!
    CHECK(app.lifecycle().is_cpu_boost_active());
    CHECK(app.active_boost_reason() == 'B');

    // Boot into Map017 Title Screen
    platform::InputFrame idle{};
    for (int i = 0; i < 180; ++i) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        if (app.runtime().current_map_id() == 17) break;
    }
    CHECK(app.runtime().current_map_id() == 17);
    // Map017 runs a 24f Scene_Map fade-in alongside EV2 autorun (`bst=E`), then drops to `bst=0`!
    for (int i = 0; i < 36 && app.lifecycle().is_cpu_boost_active(); ++i) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
    }
    CHECK_MSG(!app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == '0',
              std::string("Cold-boot CPU boost must turn OFF once Map017 reaches steady gameplay! reason=") +
                  app.active_boost_reason() + " post_load=" + std::to_string(app.post_load_boost_frames()) +
                  " spike_hold=" + std::to_string(app.spike_boost_hold_frames()));

    // Verify RAII save/load boost wrapper brackets StorageManager.save/load without sticking ON
    {
        const std::uint64_t en0 = app.lifecycle().cpu_boost_enable_count();
        const std::uint64_t dis0 = app.lifecycle().cpu_boost_disable_count();
        CHECK_MSG(app.runtime().eval_script(
            "(function(){ StorageManager.save(1, JSON.stringify({ok:1})); "
            "var s = StorageManager.load(1); if (!s || s.indexOf('ok') < 0) throw new Error('save'); })()",
            err), err);
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.lifecycle().cpu_boost_enable_count() >= en0 + 2u);
        CHECK(app.lifecycle().cpu_boost_disable_count() >= dis0 + 2u);
    }

    // Verify SwitchUiSkin localized $dataSystem.terms & sai_Scenefile
    {
        std::string term_chk;
        CHECK_MSG(app.runtime().eval_to_string(
            "$dataSystem.terms.commands[25] + '|' + $dataSystem.terms.messages.alwaysDash + '|' + "
            "PluginManager.parameters('sai_Scenefile')['hizuke TEXT']",
            term_chk, err), err);
        CHECK_MSG(term_chk == "出售|自动奔跑|日期：", "Localized UI mismatch: " + term_chk);
    }

    // Verify 720p <-> 1080p hot-swap + focus pause/resume
    app.lifecycle().set_host_docked(true);
    CHECK(app.tick_once(1.0f / 60.0f, idle));
    app.lifecycle().set_host_docked(false);
    CHECK(app.tick_once(1.0f / 60.0f, idle));
    app.lifecycle().set_host_focused(false);
    CHECK(app.tick_once(1.0f / 60.0f, idle));
    app.lifecycle().set_host_focused(true);
    app.lifecycle().trigger_host_resume_for_test();
    CHECK(app.tick_once(1.0f / 60.0f, idle));

    // Transfer to Map034 (MathDrill) and verify scoped transition boost + real closed-loop A1 assist!
    CHECK_MSG(app.runtime().eval_script(
        "$gamePlayer.reserveTransfer(34, 8, 5, 0, 0);", err), err);
    bool saw_transfer_boost = false;
    for (int i = 0; i < 180 && app.runtime().current_map_id() != 34; ++i) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        if (app.lifecycle().is_cpu_boost_active()) saw_transfer_boost = true;
    }
    CHECK(app.runtime().current_map_id() == 34);
    CHECK_MSG(saw_transfer_boost, "Map transfer must activate scoped CPU boost while loading!");
    // Map034 starts a 24f Scene_Map fade-in alongside autorun setup (`bst=E`), then drops to `bst=0`.
    for (int i = 0; i < 36 && app.lifecycle().is_cpu_boost_active(); ++i) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
    }
    CHECK_MSG(!app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == '0',
              std::string("Scoped CPU boost must turn OFF once Map034 finishes loading! reason=") +
                  app.active_boost_reason() + " post_load=" + std::to_string(app.post_load_boost_frames()) +
                  " spike_hold=" + std::to_string(app.spike_boost_hold_frames()));
    CHECK_MSG(app.runtime().eval_script(
        "(function(){"
        " $gameMap.events().forEach(function(e){ if (e && e.page() && e.page().trigger === 3) e.erase(); });"
        " $gameMap._interpreter.clear();"
        " $gameMessage.clear();"
        " if (typeof $gameMessageEx !== 'undefined' && $gameMessageEx && $gameMessageEx.window) {"
        "   for (var i = 1; i <= 10; ++i) { var w = $gameMessageEx.window(i); if (w && w.terminate) w.terminate(); }"
        " }"
        " $gameScreen.clearPictures();"
        " $gameScreen.startFadeIn(1);"
        " $gameSwitches.setValue(385, false);"
        " $gameSwitches.setValue(387, false);"
        " $gameSwitches.setValue(389, false);"
        " $gameSwitches.setValue(115, false);"
        " $gameVariables.setValue(832, 10);"
        " $gameSwitches.setValue(41, true);"
        " $gameSwitches.setValue(386, true);"
        " $gameVariables.setValue(179, 690);"
        " $gameVariables.setValue(180, 350);"
        " $gameVariables.setValue(178, 0);"
        "})()", err), err);
    // Wait for Scene_Map fade-in (24 frames) so is_screen_fading clears before gamepad input!
    for (int i = 0; i < 32; ++i) CHECK(app.tick_once(1.0f / 60.0f, idle));
    {
        platform::InputFrame up{};
        up.buttons_down = Btn::Up;
        CHECK(app.tick_once(1.0f / 60.0f, up));
        CHECK(app.input_fusion().gauge_assist_tier() == 1);
        CHECK(app.tick_once(1.0f / 60.0f, up));
        CHECK(app.input_fusion().gauge_assist_tier() == 2);
        // Step 45 frames while closed-loop MouseDown(0) raises real CE0127 Var[180]!
        for (int i = 0; i < 45; ++i) CHECK(app.tick_once(1.0f / 60.0f, idle));
        const int y_after = app.runtime().variable_int(180);
        CHECK_MSG(y_after < 330, "Real Map034 CE0127 gauge did not rise under A1 assist: y=" + std::to_string(y_after));

        // End-to-end handheld viewport (right/bottom quadrant 1152,635 -> 745x400) +
        // HOME suspend mid-touch-hold (#68 P0 & P1): TouchInput._mousePressed MUST clear on focus loss!
        platform::InputFrame hold_touch{};
        hold_touch.touch_just_pressed = true;
        hold_touch.touch_down = true;
        hold_touch.touch_x = 1152.0f;
        hold_touch.touch_y = 635.0f;
        CHECK(app.tick_once(1.0f / 60.0f, hold_touch));
        CHECK_MSG(app.input_fusion().pointer_x() > 650.0f && app.input_fusion().pointer_y() > 340.0f,
                  "Handheld viewport touch mapping failed in WinterApp::tick_once");
        std::string mp_before;
        CHECK_MSG(app.runtime().eval_to_string("String(!!TouchInput._mousePressed)", mp_before, err), err);
        CHECK_MSG(mp_before == "true", "Expected TouchInput._mousePressed=true during direct touch hold");
        app.lifecycle().set_host_focused(false);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        std::string mp_after;
        CHECK_MSG(app.runtime().eval_to_string("String(!!TouchInput._mousePressed)", mp_after, err), err);
        CHECK_MSG(mp_after == "false", "TouchInput._mousePressed stuck true across HOME focus loss!");
        app.lifecycle().set_host_focused(true);
        app.lifecycle().trigger_host_resume_for_test();
        CHECK(app.tick_once(1.0f / 60.0f, idle));
    }

    // Verify real Map026 (Sw[1]==ON) exports hub_shortcuts_active == true in MvUiInputState
    {
        CHECK_MSG(app.runtime().eval_script(
            "(function(){"
            " $gameSwitches.setValue(41, false);"
            " $gameSwitches.setValue(386, false);"
            " $gameSwitches.setValue(1, true);"
            " $gamePlayer.reserveTransfer(26, 8, 5, 0, 0);"
            "})()", err), err);
        for (int i = 0; i < 180 && app.runtime().current_map_id() != 26; ++i) {
            CHECK(app.tick_once(1.0f / 60.0f, idle));
        }
        CHECK(app.runtime().current_map_id() == 26);
        CHECK_MSG(app.runtime().eval_script(
            "(function(){"
            " $gameMap.events().forEach(function(e){ if (e && e.page() && e.page().trigger === 3) e.erase(); });"
            " $gameMap._interpreter.clear();"
            " $gameMessage.clear();"
            " if (typeof $gameMessageEx !== 'undefined' && $gameMessageEx && $gameMessageEx.window) {"
            "   for (var i = 1; i <= 10; ++i) { var w = $gameMessageEx.window(i); if (w && w.terminate) w.terminate(); }"
            " }"
            " $gameScreen.startFadeIn(1);"
            " $gameSwitches.setValue(1, true);"
            " $gameSwitches.setValue(3, false);"
            " $gameSwitches.setValue(7, false);"
            " $gameSwitches.setValue(39, false);"
            " $gameSwitches.setValue(41, false);"
            " $gameSwitches.setValue(78, false);"
            "})()", err), err);
        for (int i = 0; i < 32; ++i) CHECK(app.tick_once(1.0f / 60.0f, idle));
        MvUiInputState m26_ui{};
        app.runtime().query_ui_input_state(m26_ui);
        CHECK(m26_ui.map_id == 26);
        CHECK(m26_ui.gameplay_mode == MvGameplayMode::NormalHub);
        CHECK(m26_ui.hub_shortcuts_active);
        platform::InputFrame r_btn{};
        r_btn.buttons_down = Btn::R;
        CHECK(app.tick_once(1.0f / 60.0f, r_btn));
        CHECK(app.tick_once(1.0f / 60.0f, idle));
    }

    // Transfer to Map010 Hub for 2,500-frame real-asset soak + verify ONX1 [PERF] with `vsync=`
    CHECK_MSG(app.runtime().eval_script(
        "(function(){"
        " $gameSwitches.setValue(41, false);"
        " $gameSwitches.setValue(386, false);"
        " $gamePlayer.reserveTransfer(10, 9, 10, 0, 0);"
        "})()", err), err);
    for (int i = 0; i < 180 && app.runtime().current_map_id() != 10; ++i) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
    }
    CHECK(app.runtime().current_map_id() == 10);
    CHECK_MSG(app.runtime().eval_script(
        "(function(){"
        " $gameMap.events().forEach(function(e){ if (e && e.page() && e.page().trigger === 3) e.erase(); });"
        " $gameMap._interpreter.clear();"
        " $gameSwitches.setValue(7, false);"
        " $gameScreen.showPicture(1, 'Living_0000', 0, 0, 0, 100, 100, 255, 0);"
        "})()", err), err);

    // Verify single query_ui_input_state() per steady-state frame (#70 P1)
    CHECK(app.tick_once(1.0f / 60.0f, idle)); // Prime cached post-step state on Map010
    const std::uint64_t q_before = app.ui_state_query_count();
    for (int f = 0; f < 10; ++f) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
    }
    const std::uint64_t q_delta = app.ui_state_query_count() - q_before;
    CHECK_MSG(q_delta == 10u,
              "Expected 1 query_ui_input_state() per steady frame, got " + std::to_string(q_delta));

    for (int f = 0; f < 2500; ++f) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
    }

    // Verify ONX1 UsbTelemetry captured `[PERF]` with `vsync=`, `ur=`, `gc=`, `ev=`, and `bst=0`
    CHECK(!app.lifecycle().is_cpu_boost_active());
    CHECK(app.active_boost_reason() == '0');
    const std::string logs = UsbTelemetry::instance().format_logs_jsonl(false);
    CHECK_MSG(logs.find("PERF") != std::string::npos && logs.find("vsync=") != std::string::npos &&
                  logs.find("ur=") != std::string::npos && logs.find("gc=") != std::string::npos &&
                  logs.find("ev=") != std::string::npos && logs.find("bst=0") != std::string::npos,
              "ONX1 UsbTelemetry missing [PERF] with vsync=/ur=/gc=/ev=/bst=0 breakdown!");

    // Verify kMaxContinuousBoostSec safety cap drops boost even if a loading transition persists
    CHECK_MSG(app.runtime().eval_script("$gamePlayer.reserveTransfer(26, 8, 5, 0, 0);", err), err);
    CHECK(app.tick_once(1.0f / 60.0f, idle));
    CHECK(app.lifecycle().is_cpu_boost_active());
    CHECK(app.tick_once(WinterApp::kMaxContinuousBoostSec + 0.5f, idle));
    CHECK_MSG(!app.lifecycle().is_cpu_boost_active(),
              "kMaxContinuousBoostSec hard cap failed to drop stuck loading boost!");
    CHECK(app.cpu_boost_cooldown_sec() >= WinterApp::kBoostCooldownSec - 0.01f);

    // Verify Bitmap.snap stays 100% uncontaminated by SwitchGamepadOverlay
    CHECK_MSG(app.runtime().eval_script(
        "var snap = SceneManager.snap(); if (!snap || snap.width !== 745 || snap.height !== 400) throw new Error('bad snap');",
        err), err);

    CHECK_MSG(app.runtime().js_error_count() == 0u, app.runtime().last_error());
    CHECK_MSG(app.runtime().missing_asset_count() == 0u, "Unexpected missing assets in 2500f soak");

    app.shutdown();
    CHECK(app.last_shutdown_live_textures() == 0u);
    UsbTelemetry::instance().reset_for_test();
    std::printf("[TEST] WinterApp missing-data + real Map034 A1 + ONX1 [PERF] + 2,500f soak (live_tex=0) OK\n");
}

// ---------------------------------------------------------------------------
// 5. Zero-alloc USB telemetry formatting (`<= 215 B`) & `short_sync_url` unit tests
// ---------------------------------------------------------------------------
void test_telemetry_formatting_and_short_url() {
    // 5a. short_sync_url edge cases (empty, data:, basename, 32-char cap, UTF-8 safe truncation, small cap)
    {
        char buf[64]{};
        CHECK(std::string(WinterApp::short_sync_url("", buf, sizeof(buf))) == "-");
        CHECK(std::string(WinterApp::short_sync_url("img/pictures/", buf, sizeof(buf))) == "-");
        CHECK(std::string(WinterApp::short_sync_url(
                  "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJ",
                  buf, sizeof(buf))) == "data:img");
        CHECK(std::string(WinterApp::short_sync_url("img/system/Window.png", buf, sizeof(buf))) ==
              "Window.png");
        CHECK(std::string(WinterApp::short_sync_url("plain_icon.png", buf, sizeof(buf))) ==
              "plain_icon.png");
        CHECK(std::string(WinterApp::short_sync_url(
                  "img/pictures/D_3_Living_KitchensideTall1_0000.png", buf, sizeof(buf))) ==
              "D_3_Living_KitchensideTall1_0000");
        CHECK(std::strlen(buf) == 32u);

        // Multi-byte UTF-8 CJK basename > 32 bytes must truncate cleanly on codepoint boundary!
        const char* utf8_url =
            "img/pictures/\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2"
            "\xE6\xB5\x8B\xE8\xAF\x95\xE8\xB6\x85\xE9\x95\xBF\xE5\x9B\xBE\xE7\x89\x87.png";
        WinterApp::short_sync_url(utf8_url, buf, sizeof(buf));
        const std::size_t ulen = std::strlen(buf);
        CHECK(ulen <= 32u);
        CHECK(ulen == 30u); // 10 x 3-byte CJK chars (never splits the 11th 3-byte char at byte 32)
        // Verify valid UTF-8 sequences throughout
        std::size_t idx = 0u;
        while (idx < ulen) {
            const auto b = static_cast<unsigned char>(buf[idx]);
            if ((b & 0x80u) == 0u) {
                idx += 1u;
            } else if ((b & 0xF0u) == 0xE0u) {
                CHECK(idx + 2u < ulen);
                CHECK((static_cast<unsigned char>(buf[idx + 1u]) & 0xC0u) == 0x80u);
                CHECK((static_cast<unsigned char>(buf[idx + 2u]) & 0xC0u) == 0x80u);
                idx += 3u;
            } else {
                CHECK_MSG(false, "Unexpected UTF-8 lead byte after truncation");
                break;
            }
        }

        // Small output buffer & null guards
        char tiny[6]{};
        WinterApp::short_sync_url("img/pictures/abcdefghi.png", tiny, sizeof(tiny));
        CHECK(std::string(tiny) == "abcde");
        CHECK(std::string(WinterApp::short_sync_url("img/a.png", nullptr, 0u)).empty());
    }

    // 5b. Fade/blackout flag mapping
    CHECK(WinterApp::fade_flag_char(0u, false) == 'b');
    CHECK(WinterApp::fade_flag_char(0u, true) == 'b');
    CHECK(WinterApp::fade_flag_char(120u, false) == 'f');
    CHECK(WinterApp::fade_flag_char(244u, false) == 'f');
    CHECK(WinterApp::fade_flag_char(255u, true) == 'f');
    CHECK(WinterApp::fade_flag_char(245u, false) == '-');
    CHECK(WinterApp::fade_flag_char(255u, false) == '-');

    // 5c. Apocalyptic worst-case [PERF] & [SPIKE] formatting MUST stay <= 215 B (ZERO truncation!)
    UsbTelemetry::instance().reset_for_test();
    UsbTelemetry::instance().set_enabled(true);
    {
        WinterApp::PerfLogFields pf{};
        pf.map_id = 168;
        pf.scene = "Scene_Glossary_VeryLongName";
        pf.fps = 120.0;
        pf.avg_cpu_ms = 999.9;
        pf.p95_cpu_ms = 999.9;
        pf.max_cpu_ms = 999.9;
        pf.ui_us = 9999u;
        pf.js_us = 999999u;
        pf.ext_us = 9999u;
        pf.beg_us = 9999u;
        pf.vsync_us = 16667u;
        pf.ren_us = 9999u;
        pf.end_us = 9999u;
        pf.cmd_count = 999u;
        pf.merges = 999u;
        pf.layers = 16u;
        pf.held_frame = true;
        pf.uploads = 99u;
        pf.subrect_uploads = 99u;
        pf.upload_kib = 99999u;
        pf.skipped_unready_draws = 9999u;
        pf.sdec_count = 99u;
        pf.sdec_us = 999999u;
        pf.gc_count = 9u;
        pf.gc_us = 999999u;
        pf.active_event_id = 999;
        pf.active_common_event_id = 1000;
        pf.interp_depth = 8u;
        pf.fade_flag = 'b';
        pf.core1_pending = 99u;
        pf.core1_dedup_hits = 99999u;
        pf.core1_mib = 512u;
        pf.vram_mib = 320u;
        pf.boost_reason = 'L';

        char buf[300]{};
        const std::size_t len = WinterApp::format_perf_log(buf, sizeof(buf), pf);
        const std::string line(buf);
        CHECK_MSG(len == line.size() && len <= WinterApp::kMaxTelemetryLineBytes,
                  "Worst-case [PERF] exceeded 215 B: len=" + std::to_string(len) + " line=" + line);
        CHECK(line.find("m=168/Scene_Gl ") == 0u);
        CHECK(line.find("vsync=16667") != std::string::npos);
        CHECK(line.find("ur=9999") != std::string::npos);
        CHECK(line.find("sd=99/999999u") != std::string::npos);
        CHECK(line.find("gc=9/999999u") != std::string::npos);
        CHECK(line.find("ev=999/1000d8b") != std::string::npos);
        CHECK(line.find("c1=99/99999/512M v=320M bst=L") != std::string::npos);

        // Round-trip through TelemetryLogSlot::msg (223 B cap) must preserve trailing bst=L intact
        UsbTelemetry::instance().record_log(1, "PERF", line);
        const std::string j = UsbTelemetry::instance().format_logs_jsonl(false);
        CHECK(j.find("ur=9999") != std::string::npos);
        CHECK(j.find("v=320M bst=L") != std::string::npos);
    }

    {
        WinterApp::SpikeLogFields sf{};
        sf.frame = 9999999u;
        sf.map_id = 168;
        sf.dt_ms = 999.9;
        sf.cpu_ms = 9999.99;
        sf.ui_us = 99999u;
        sf.js_us = 9999999u;
        sf.ext_us = 99999u;
        sf.beg_us = 99999u;
        sf.vsync_us = 99999u;
        sf.ren_us = 99999u;
        sf.end_us = 99999u;
        sf.upload_kib = 99999u;
        sf.skipped_unready_draws = 9999u;
        sf.sdec_count = 99u;
        sf.sdec_us = 999999u;
        sf.sync_url = "img/pictures/D_3_Living_KitchensideTall1_0000_SuperLong.png";
        sf.gc_count = 99u;
        sf.gc_us = 999999u;
        sf.active_event_id = 999;
        sf.active_common_event_id = 1000;
        sf.interp_depth = 8u;
        sf.fade_flag = 'b';
        sf.boost_reason = 'S';

        char buf[300]{};
        const std::size_t len = WinterApp::format_spike_log(buf, sizeof(buf), sf);
        const std::string line(buf);
        CHECK_MSG(len == line.size() && len <= WinterApp::kMaxTelemetryLineBytes,
                  "Worst-case [SPIKE] exceeded 215 B: len=" + std::to_string(len) + " line=" + line);
        CHECK(line.find("vsync=99999") != std::string::npos);
        CHECK(line.find("ur=9999") != std::string::npos);
        CHECK(line.find("sd=99(999999u,D_3_Living_KitchensideTall1_0000)") != std::string::npos);
        CHECK(line.find("gc=99(999999u)") != std::string::npos);
        CHECK(line.find("ev=999/1000d8b bst=S") != std::string::npos);

        UsbTelemetry::instance().record_log(2, "SPIKE", line);
        const std::string j = UsbTelemetry::instance().format_logs_jsonl(false);
        CHECK(j.find("ur=9999") != std::string::npos);
        CHECK(j.find("ev=999/1000d8b bst=S") != std::string::npos);

        // data: URL shortens to "data:img"
        sf.sync_url = "data:image/png;base64,AAAABBBBCCCC";
        sf.sdec_count = 1u;
        sf.sdec_us = 1234u;
        sf.boost_reason = 'G';
        (void)WinterApp::format_spike_log(buf, sizeof(buf), sf);
        CHECK(std::string(buf).find("sd=1(1234u,data:img)") != std::string::npos);
        CHECK(std::string(buf).find("bst=G") != std::string::npos);
    }
    UsbTelemetry::instance().reset_for_test();
    std::printf("[TEST] Telemetry [PERF]/[SPIKE] (<=215 B worst-case) & short_sync_url OK\n");
}

// ---------------------------------------------------------------------------
// 6. Unified CPU boost controller (B/L+4f/E/S/G/nested/H/wall-cap/cooldown/focus/shutdown)
// ---------------------------------------------------------------------------
void test_winter_app_unified_boost_and_telemetry() {
    const fs::path sample = fs::path(WINTER_SOURCE_DIR) / "\xE6\xA0\xB7\xE6\x9C\xAC" / "clean_v104";
    if (!fs::is_regular_file(sample / "data" / "System.json")) {
        std::printf("[TEST] Skipping unified boost controller real-asset test (clean_v104 absent)\n");
        return;
    }

    TempDir tmp("unified_boost");
    UsbTelemetry::instance().reset_for_test();

    WinterApp app;
    WinterAppOptions opts{};
    opts.data_dir_override = sample.string();
    opts.save_dir_override = (tmp.path / "save").string();
    opts.error_log_override = (tmp.path / "last_error.log").string();
    opts.enable_usb_telemetry = true;

    std::string err;
    CHECK_MSG(app.init(opts, err), err);

    // 6a. Reason 'B': cold boot boost active immediately after init
    CHECK(app.lifecycle().is_cpu_boost_active());
    CHECK(app.active_boost_reason() == 'B');

    platform::InputFrame idle{};
    for (int i = 0; i < 180; ++i) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        if (app.runtime().current_map_id() == 17) break;
    }
    CHECK(app.runtime().current_map_id() == 17);
    for (int i = 0; i < 36 && app.lifecycle().is_cpu_boost_active(); ++i) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
    }
    CHECK(!app.lifecycle().is_cpu_boost_active());
    CHECK(app.active_boost_reason() == '0');

    // 6b. Reason 'L' + exact 4-frame post-transition holdover on Map017 -> Map026 (steady map)
    //     Force calm CPU sample (8 ms) so ASan slowness never arms 'H' during this check.
    app.set_host_forced_frame_cpu_us_for_test(8'000u);
    CHECK_MSG(app.runtime().eval_script("$gamePlayer.reserveTransfer(26, 8, 5, 0, 0);", err), err);
    bool saw_loading_L = false;
    bool saw_holdover_4 = false;
    for (int i = 0; i < 60; ++i) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        if (app.active_boost_reason() == 'L') saw_loading_L = true;
        if (app.post_load_boost_frames() == WinterApp::kPostLoadHoldoverFrames) {
            saw_holdover_4 = true;
            break;
        }
    }
    CHECK_MSG(saw_loading_L, "Transfer must activate 'L' boost");
    CHECK_MSG(saw_holdover_4, "is_loading_transition true->false must arm 4-frame post-load holdover");
    CHECK(app.lifecycle().is_cpu_boost_active());
    CHECK(app.active_boost_reason() == 'L');
    // Clear any Map026 autorun/fade so holdover decay is observed cleanly on steady frames
    CHECK_MSG(app.runtime().eval_script(
        "$gameMap.events().forEach(function(e){ if (e && e.page() && e.page().trigger === 3) e.erase(); });"
        "$gameMap._interpreter.clear(); $gameScreen.startFadeIn(1); $gameScreen._brightness = 255;",
        err), err);
    // Holdover frames 2, 3, 4 stay ON with reason 'L' (countdown 3 -> 2 -> 1)
    for (int expected = 3; expected >= 1; --expected) {
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK_MSG(app.post_load_boost_frames() == expected,
                  "Expected post_load_boost_frames=" + std::to_string(expected) +
                      ", got " + std::to_string(app.post_load_boost_frames()));
        CHECK(app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == 'L');
    }
    // 5th frame after transition: holdover expires to 0 and boost turns OFF!
    CHECK(app.tick_once(1.0f / 60.0f, idle));
    CHECK(app.post_load_boost_frames() == 0);
    CHECK(!app.lifecycle().is_cpu_boost_active());
    CHECK(app.active_boost_reason() == '0');

    // 6c. Reason 'E': blackout event loading active vs interactive blackout dialogue staying '0'
    CHECK_MSG(app.runtime().eval_script(
        "(function(){"
        " $gameScreen._brightness = 0;"
        " $gameMessage.clear();"
        " $gameMap._interpreter._list = [{code: 230, indent: 0, parameters: [120]}, {code: 0, indent: 0, parameters: []}];"
        " $gameMap._interpreter._index = 0;"
        " $gameMap._interpreter._waitCount = 120;"
        " $gameMap._interpreter._eventId = 78;"
        "})()", err), err);
    CHECK(app.tick_once(1.0f / 60.0f, idle));
    CHECK(app.lifecycle().is_cpu_boost_active());
    CHECK_MSG(app.active_boost_reason() == 'E',
              std::string("Expected 'E' during blackout autorun, got ") + app.active_boost_reason());

    // Open interactive blackout dialogue (message busy while still brightness==0 & event running)
    CHECK_MSG(app.runtime().eval_script("$gameMessage.add('Blackout dialogue');", err), err);
    CHECK(app.tick_once(1.0f / 60.0f, idle));
    CHECK_MSG(!app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == '0',
              std::string("Interactive blackout dialogue must stay Normal (bst=0), got ") +
                  app.active_boost_reason());

    // Return to steady lit gameplay (properly close Window_Message opened by $gameMessage.add!)
    CHECK_MSG(app.runtime().eval_script(
        "(function(){"
        " $gameMessage.clear();"
        " if (SceneManager._scene && SceneManager._scene._messageWindow) {"
        "   SceneManager._scene._messageWindow.terminateMessage();"
        "   SceneManager._scene._messageWindow.openness = 0;"
        " }"
        " $gameMap._interpreter.clear();"
        " $gameScreen._brightness = 255;"
        "})()", err), err);
    CHECK(app.tick_once(1.0f / 60.0f, idle));
    CHECK(!app.lifecycle().is_cpu_boost_active());
    CHECK(app.active_boost_reason() == '0');

    // 6d. Reasons 'S' & 'G', nested 'G' inside 'S' (zero premature drop & zero redundant IPC!),
    //     and sticky step_scope_boost_reason_ in [SPIKE]
    {
        // Single-IPC full saveGameWithoutRescue (covers snap + stringify + LZ + file2 + global!)
        const std::uint64_t en0 = app.lifecycle().cpu_boost_enable_count();
        const std::uint64_t dis0 = app.lifecycle().cpu_boost_disable_count();
        CHECK_MSG(app.runtime().eval_script(
            "if (!DataManager.saveGameWithoutRescue(2)) throw new Error('save2 failed');", err), err);
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == '0');
        CHECK_MSG(app.lifecycle().cpu_boost_enable_count() == en0 + 1u &&
                      app.lifecycle().cpu_boost_disable_count() == dis0 + 1u,
                  "saveGameWithoutRescue must use exactly 1 enable + 1 disable IPC pair!");

        // Single-IPC full loadGameWithoutRescue
        const std::uint64_t en1 = app.lifecycle().cpu_boost_enable_count();
        const std::uint64_t dis1 = app.lifecycle().cpu_boost_disable_count();
        CHECK_MSG(app.runtime().eval_script(
            "if (!DataManager.loadGameWithoutRescue(2)) throw new Error('load2 failed');", err), err);
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.lifecycle().cpu_boost_enable_count() == en1 + 1u);
        CHECK(app.lifecycle().cpu_boost_disable_count() == dis1 + 1u);

        // Nested real QuickJS JS_RunGC ('G') inside 'S': GC ending MUST NOT drop outer 'S' boost!
        const std::uint64_t en2 = app.lifecycle().cpu_boost_enable_count();
        const std::uint64_t dis2 = app.lifecycle().cpu_boost_disable_count();
        CHECK_MSG(app.runtime().eval_script("globalThis.__winter.boostScope(true, 'S');", err), err);
        CHECK(app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == 'S');
        CHECK(app.lifecycle().cpu_boost_enable_count() == en2 + 1u);
        JS_RunGC(app.runtime().bridge().runtime());
        CHECK_MSG(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'S',
                  "Closing nested real JS_RunGC ('G') must NEVER prematurely drop outer 'S' scope!");
        CHECK(app.lifecycle().cpu_boost_enable_count() == en2 + 1u);
        CHECK(app.lifecycle().cpu_boost_disable_count() == dis2);
        CHECK_MSG(app.runtime().eval_script("globalThis.__winter.boostScope(false, 'S');", err), err);
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == '0');
        CHECK(app.lifecycle().cpu_boost_disable_count() == dis2 + 1u);

        // Standalone real QuickJS JS_RunGC ('G'): single IPC pair + gc_count>=1!
        {
            const std::uint64_t en_gc = app.lifecycle().cpu_boost_enable_count();
            const std::uint64_t dis_gc = app.lifecycle().cpu_boost_disable_count();
            const std::uint32_t gc_before = app.runtime().last_step_perf().gc_count;
            JS_RunGC(app.runtime().bridge().runtime());
            CHECK(!app.lifecycle().is_cpu_boost_active());
            CHECK(app.active_boost_reason() == '0');
            CHECK(app.lifecycle().cpu_boost_enable_count() == en_gc + 1u);
            CHECK(app.lifecycle().cpu_boost_disable_count() == dis_gc + 1u);
            CHECK(app.runtime().last_step_perf().gc_count >= gc_before + 1u);
        }

        // Standalone 'G' GC scope (real QuickJS GC triggered inside step_frame via setTimeout)
        // + sticky step_scope_boost_reason_ reported in [SPIKE] even after scope closed!
        UsbTelemetry::instance().reset_for_test();
        UsbTelemetry::instance().set_enabled(true);
        const std::uint64_t en3 = app.lifecycle().cpu_boost_enable_count();
        const std::uint64_t dis3 = app.lifecycle().cpu_boost_disable_count();
        app.set_host_forced_frame_cpu_us_for_test(24'000u);
        CHECK_MSG(app.runtime().eval_script(
            "setTimeout(function(){"
            "  globalThis.__winter.boostScope(true, 'G');"
            "  var arr = []; for (var i = 0; i < 4000; ++i) arr.push({k:i, s:'gc_'+i});"
            "  arr = null;"
            "  globalThis.__winter.boostScope(false, 'G');"
            "}, 0);", err), err);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.lifecycle().cpu_boost_enable_count() >= en3 + 1u);
        CHECK(app.lifecycle().cpu_boost_disable_count() >= dis3 + 1u);
        CHECK(app.last_step_scope_boost_reason() == 'G');
        const std::string spike_g = UsbTelemetry::instance().format_logs_jsonl(false);
        CHECK_MSG(spike_g.find("SPIKE") != std::string::npos &&
                      spike_g.find("bst=G") != std::string::npos &&
                      spike_g.find("gc=") != std::string::npos &&
                      spike_g.find("ev=") != std::string::npos &&
                      spike_g.find("vsync=") != std::string::npos,
                  "Expected [SPIKE] to report sticky bst=G from transient GC scope! logs=" + spike_g);
        // Clear 'H' armed by the 24ms forced spike using 2 calm frames
        app.set_host_forced_frame_cpu_us_for_test(8'000u);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(!app.lifecycle().is_cpu_boost_active());
    }

    // 6e. Reason 'H': adaptive 20 ms spike holdover (8f countdown, 2 consecutive <12ms early release,
    //     steady 4-11 ms strictly bst=0)
    {
        // Normal 60 FPS gameplay (4-11 ms) MUST stay bst=0!
        const std::uint64_t steady_samples[] = {4'000u, 6'500u, 9'000u, 11'000u, 11'999u, 8'000u};
        for (std::uint64_t us : steady_samples) {
            app.set_host_forced_frame_cpu_us_for_test(us);
            CHECK(app.tick_once(1.0f / 60.0f, idle));
            CHECK(!app.lifecycle().is_cpu_boost_active());
            CHECK(app.active_boost_reason() == '0');
            CHECK(app.spike_boost_hold_frames() == 0);
        }

        // Single 22 ms spike arms 8-frame 'H' holdover
        app.set_host_forced_frame_cpu_us_for_test(22'000u);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == 'H');
        CHECK(app.spike_boost_hold_frames() == WinterApp::kSpikeBoostHoldFrames);

        // 1 calm frame (<12ms) -> NOT released yet; 1 medium frame (15ms) -> resets calm streak;
        // then 2 consecutive calm frames (<12ms) -> early release!
        app.set_host_forced_frame_cpu_us_for_test(10'000u);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'H');
        CHECK(app.spike_boost_hold_frames() == 7);

        app.set_host_forced_frame_cpu_us_for_test(15'000u);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'H');
        CHECK(app.spike_boost_hold_frames() == 6);

        app.set_host_forced_frame_cpu_us_for_test(10'000u);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'H');
        CHECK(app.spike_boost_hold_frames() == 5);

        app.set_host_forced_frame_cpu_us_for_test(11'500u);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == '0');
        CHECK(app.spike_boost_hold_frames() == 0);

        // Full 8-frame countdown expiry with medium 15 ms frames (exact 20ms boundary arms it)
        app.set_host_forced_frame_cpu_us_for_test(20'000u);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'H');
        CHECK(app.spike_boost_hold_frames() == 8);

        app.set_host_forced_frame_cpu_us_for_test(15'000u);
        for (int rem = 7; rem >= 1; --rem) {
            CHECK(app.tick_once(1.0f / 60.0f, idle));
            CHECK(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'H');
            CHECK(app.spike_boost_hold_frames() == rem);
        }
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == '0');
        CHECK(app.spike_boost_hold_frames() == 0);
    }

    // 6f. Wall-clock 10s continuous safety cap (with normal 1/60s dt!) + 3.0s cooldown +
    //     focus-loss/resume wall-jump skip + shutdown auto-restore
    {
        app.set_host_forced_frame_cpu_us_for_test(8'000u);
        CHECK_MSG(app.runtime().eval_script(
            "(function(){"
            " $gameScreen._brightness = 0;"
            " $gameMessage.clear();"
            " $gameMap._interpreter._list = [{code: 230, indent: 0, parameters: [999]}, {code: 0, indent: 0, parameters: []}];"
            " $gameMap._interpreter._index = 0;"
            " $gameMap._interpreter._waitCount = 999;"
            " $gameMap._interpreter._eventId = 78;"
            "})()", err), err);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        MvUiInputState dbg_ui{};
        app.runtime().query_ui_input_state(dbg_ui);
        CHECK_MSG(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'E',
                  std::string("6f initial 'E' failed: active=") +
                      (app.lifecycle().is_cpu_boost_active() ? "1" : "0") +
                      " reason=" + app.active_boost_reason() +
                      " map=" + std::to_string(dbg_ui.map_id) +
                      " is_map=" + std::to_string(dbg_ui.is_map_scene) +
                      " br=" + std::to_string(dbg_ui.screen_brightness) +
                      " fade=" + std::to_string(dbg_ui.is_screen_fading) +
                      " ev=" + std::to_string(dbg_ui.is_event_running) +
                      " msg=" + std::to_string(dbg_ui.is_message_busy) +
                      " blk=" + std::to_string(dbg_ui.has_blocking_message_window) +
                      " menu=" + std::to_string(dbg_ui.is_choice_or_menu) +
                      " bo=" + std::to_string(dbg_ui.is_blackout_event_loading));

        // Advance real wall clock in 3.0s steps while dt stays normal 1/60s
        for (int s = 0; s < 3; ++s) {
            app.advance_host_wall_clock_for_test(3.0f);
            CHECK(app.tick_once(1.0f / 60.0f, idle));
            CHECK(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'E');
        }
        // Push past 10.0s -> cap MUST drop boost and enforce 3.0s cooldown!
        app.advance_host_wall_clock_for_test(1.5f);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == '0');
        CHECK(app.cpu_boost_cooldown_sec() >= WinterApp::kBoostCooldownSec - 0.01f);

        // During cooldown (1.5s elapsed < 3.0s): boost stays blocked even for 'E', 'S', or 25ms spike!
        app.advance_host_wall_clock_for_test(1.5f);
        app.set_host_forced_frame_cpu_us_for_test(25'000u);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == '0');
        CHECK(app.spike_boost_hold_frames() == 0);
        const std::uint64_t en_cd = app.lifecycle().cpu_boost_enable_count();
        CHECK_MSG(app.runtime().eval_script("StorageManager.save(1, JSON.stringify({cd:1}));", err), err);
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.lifecycle().cpu_boost_enable_count() == en_cd);

        // After remaining 1.6s (total >= 3.0s): cooldown clears and 'E' re-enables cleanly!
        app.set_host_forced_frame_cpu_us_for_test(8'000u);
        app.advance_host_wall_clock_for_test(1.6f);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.cpu_boost_cooldown_sec() == 0.0f);
        CHECK(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'E');

        // Focus loss drops boost immediately; 60s sleep wall jump is SKIPPED on resume!
        app.lifecycle().set_host_focused(false);
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(!app.lifecycle().is_cpu_boost_active());
        app.advance_host_wall_clock_for_test(60.0f);
        app.lifecycle().set_host_focused(true);
        app.lifecycle().trigger_host_resume_for_test();
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK_MSG(app.lifecycle().is_cpu_boost_active() && app.active_boost_reason() == 'E',
                  "Post-sleep wall jump must be skipped on resume so 10s cap is not falsely tripped!");
        CHECK(app.cpu_boost_cooldown_sec() == 0.0f);
    }

    // Shutdown while boosted auto-restores Normal cleanly with 0 live textures & 0 errors
    CHECK(app.lifecycle().is_cpu_boost_active());
    app.shutdown();
    CHECK(app.last_shutdown_live_textures() == 0u);
    CHECK(app.active_boost_reason() == '0');
    UsbTelemetry::instance().reset_for_test();
    std::printf("[TEST] WinterApp unified CPU boost (B/L+4f/E/S/G/nested/H/wall-cap/cooldown/focus/shutdown) OK\n");
}

// ---------------------------------------------------------------------------
// 7. MvDeko3dRenderer immediate GPU texture reclamation (`destroyed_surfaces`)
//    - Normal frame immediate reclamation (0 idle_prunes, NOT waiting 3,600 frames)
//    - `hold_previous_frame = true` immediate reclamation while presenting `scene_cur_` cleanly
//    - Duplicate / unknown / zero `SurfaceId`s, active-surface defensive guard, `prev_ready_tex`
//    - End-to-end MvPixiBridge + MvSceneExtractor + MvDeko3dRenderer (745x23 ShowInfo canvases)
//    - End-to-end real-asset MvRuntime + MvDeko3dRenderer (745x23 dynamic Bitmaps, no JS_RunGC)
// ---------------------------------------------------------------------------
void test_renderer_immediate_vram_reclamation() {
    const ui::ThemePalette pal = ui::ThemePalette::dark();
    const CursorRenderState no_cursor{};

    auto make_quad = [](SurfaceId sid, float x, float y, float w, float h) {
        MvDrawCmd c{};
        c.kind = MvDrawCmdKind::Quad;
        c.shader = MvShaderKind::Quad;
        c.blend = MvBlendMode::Normal;
        c.sampler = MvSamplerMode::Linear;
        c.surface = sid;
        c.is_solid = false;
        c.pos_xy[0] = x;     c.pos_xy[1] = y;
        c.pos_xy[2] = x + w; c.pos_xy[3] = y;
        c.pos_xy[4] = x + w; c.pos_xy[5] = y + h;
        c.pos_xy[6] = x;     c.pos_xy[7] = y + h;
        c.uv_xy[0] = 0.0f; c.uv_xy[1] = 0.0f;
        c.uv_xy[2] = 1.0f; c.uv_xy[3] = 0.0f;
        c.uv_xy[4] = 1.0f; c.uv_xy[5] = 1.0f;
        c.uv_xy[6] = 0.0f; c.uv_xy[7] = 1.0f;
        c.uv_clamp[0] = 0.0f; c.uv_clamp[1] = 0.0f;
        c.uv_clamp[2] = 1.0f; c.uv_clamp[3] = 1.0f;
        return c;
    };

    // 7a-7c: Direct MvDeko3dRenderer reclamation (normal, hold_previous_frame, guards, duplicates)
    {
        rhi::Deko3dBackend rhi;
        std::string err;
        CHECK_MSG(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/true, err), err);

        MvDeko3dRenderer renderer;
        CHECK(renderer.init(rhi, pal));

        std::vector<std::uint8_t> pix_sq(128u * 128u * 4u, 0xA5u);
        std::vector<std::uint8_t> pix_popup(745u * 23u * 4u, 0x5Au);

        // Frame 1: upload 3 surfaces (sid 10, 11, 12)
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.surfaces.insert_or_assign(10u, MvSurfaceView{10u, 1u, 128, 128, pix_sq.data()});
            f.surfaces.insert_or_assign(11u, MvSurfaceView{11u, 1u, 745, 23, pix_popup.data()});
            f.surfaces.insert_or_assign(12u, MvSurfaceView{12u, 1u, 745, 23, pix_popup.data()});
            f.commands.push_back(make_quad(10u, 0.0f, 0.0f, 128.0f, 128.0f));
            f.commands.push_back(make_quad(11u, 0.0f, 10.0f, 745.0f, 23.0f));
            f.commands.push_back(make_quad(12u, 0.0f, 40.0f, 745.0f, 23.0f));
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        const std::size_t vram_3 = rhi.dynamic_vram_bytes();
        CHECK(renderer.cached_surface_count() == 3u);
        CHECK(rhi.live_textures() == 3u);
        CHECK(vram_3 > 0u);
        CHECK(renderer.stats().destroyed_reclaims == 0u);
        CHECK(renderer.stats().idle_prunes == 0u);

        // Frame 2 (normal): destroy sid 11 & 12 immediately without waiting 3,600 frames!
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.surfaces.insert_or_assign(10u, MvSurfaceView{10u, 1u, 128, 128, pix_sq.data()});
            f.commands.push_back(make_quad(10u, 0.0f, 0.0f, 128.0f, 128.0f));
            f.destroyed_surfaces = {11u, 12u};
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        const std::size_t vram_1 = rhi.dynamic_vram_bytes();
        CHECK(renderer.cached_surface_count() == 1u);
        CHECK(rhi.live_textures() == 1u);
        CHECK(vram_1 > 0u && vram_1 < vram_3);
        CHECK(renderer.stats().destroyed_reclaims == 2u);
        CHECK(renderer.stats().idle_prunes == 0u);
        CHECK(rhi.missing_texture_draw_count() == 0u);

        // Frame 3 (normal): upload sid 20 & 21 alongside sid 10
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.surfaces.insert_or_assign(10u, MvSurfaceView{10u, 1u, 128, 128, pix_sq.data()});
            f.surfaces.insert_or_assign(20u, MvSurfaceView{20u, 1u, 745, 23, pix_popup.data()});
            f.surfaces.insert_or_assign(21u, MvSurfaceView{21u, 1u, 745, 23, pix_popup.data()});
            f.commands.push_back(make_quad(10u, 0.0f, 0.0f, 128.0f, 128.0f));
            f.commands.push_back(make_quad(20u, 0.0f, 10.0f, 745.0f, 23.0f));
            f.commands.push_back(make_quad(21u, 0.0f, 40.0f, 745.0f, 23.0f));
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        CHECK(renderer.cached_surface_count() == 3u);
        CHECK(rhi.live_textures() == 3u);
        CHECK(rhi.dynamic_vram_bytes() == vram_3);

        // Frame 4 (`hold_previous_frame = true`): destroyed_surfaces MUST STILL be reclaimed immediately!
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.hold_previous_frame = true;
            f.destroyed_surfaces = {20u, 21u};
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        CHECK(renderer.stats().held_frames == 1u);
        CHECK(renderer.cached_surface_count() == 1u);
        CHECK(rhi.live_textures() == 1u);
        CHECK(rhi.dynamic_vram_bytes() == vram_1);
        CHECK(renderer.stats().destroyed_reclaims == 4u);
        CHECK(renderer.stats().idle_prunes == 0u);
        CHECK(rhi.missing_texture_draw_count() == 0u);

        // Frame 5 (`hold_previous_frame = true` again): scene_cur_ presents cleanly with 0 missing draws
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.hold_previous_frame = true;
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        CHECK(renderer.stats().held_frames == 2u);
        CHECK(rhi.missing_texture_draw_count() == 0u);

        // Frame 6 (non-hold): defensive skip when sid 10 is still present in frame.surfaces,
        // plus duplicate / unknown / zero IDs in destroyed_surfaces (safe no-op)
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.surfaces.insert_or_assign(10u, MvSurfaceView{10u, 1u, 128, 128, pix_sq.data()});
            f.commands.push_back(make_quad(10u, 0.0f, 0.0f, 128.0f, 128.0f));
            f.destroyed_surfaces = {0u, 9999u, 10u, 10u, 9999u};
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        CHECK(renderer.cached_surface_count() == 1u);
        CHECK(rhi.live_textures() == 1u);
        CHECK(rhi.dynamic_vram_bytes() == vram_1);
        CHECK(renderer.stats().destroyed_reclaims == 4u);
        CHECK(rhi.missing_texture_draw_count() == 0u);

        // Frame 7 (non-hold): destroy sid 10 with duplicates + unknown + zero IDs -> freed once cleanly
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.destroyed_surfaces = {10u, 10u, 0u, 12345u, 10u};
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        CHECK(renderer.cached_surface_count() == 0u);
        CHECK(rhi.live_textures() == 0u);
        CHECK(rhi.dynamic_vram_bytes() == 0u);
        CHECK(renderer.stats().destroyed_reclaims == 5u);
        CHECK(renderer.stats().idle_prunes == 0u);
        CHECK(rhi.missing_texture_draw_count() == 0u);

        renderer.shutdown();
        rhi.wait_idle();
        CHECK(rhi.live_textures() == 0u);
        rhi.shutdown();
    }

    // 7d: Oversized resize (`prev_ready_tex` retained across multi-frame upload) destroyed mid-stream
    {
        rhi::Deko3dBackend rhi;
        std::string err;
        CHECK_MSG(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/false, err), err);

        MvDeko3dRenderer renderer;
        CHECK(renderer.init(rhi, pal));

        std::vector<std::uint8_t> small_pix(64u * 64u * 4u, 0xCCu);
        std::vector<std::uint8_t> huge_pix(2493u * 2600u * 4u, 0x33u);

        // Upload small gpu_ready texture for sid 50
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.surfaces.insert_or_assign(50u, MvSurfaceView{50u, 1u, 64, 64, small_pix.data()});
            f.commands.push_back(make_quad(50u, 0.0f, 0.0f, 64.0f, 64.0f));
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        CHECK(rhi.live_textures() == 1u);

        // Resize sid 50 to oversized 2493x2600 in Applet mode -> retains prev_ready_tex alongside tex!
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.surfaces.insert_or_assign(50u, MvSurfaceView{50u, 2u, 2493, 2600, huge_pix.data()});
            f.commands.push_back(make_quad(50u, 0.0f, 0.0f, 745.0f, 400.0f));
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        CHECK(renderer.cached_surface_count() == 1u);
        CHECK(rhi.live_textures() == 2u);
        CHECK(rhi.pending_upload_count() > 0u);

        // Destroy sid 50 mid-upload -> BOTH tex and prev_ready_tex MUST be freed immediately!
        {
            MvRenderFrame f{};
            f.width = kMvLogicalW;
            f.height = kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.destroyed_surfaces = {50u};
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        CHECK(renderer.cached_surface_count() == 0u);
        CHECK(rhi.live_textures() == 0u);
        CHECK(rhi.dynamic_vram_bytes() == 0u);
        CHECK(rhi.pending_upload_count() == 0u);
        CHECK(renderer.stats().destroyed_reclaims == 1u);

        renderer.shutdown();
        rhi.wait_idle();
        CHECK(rhi.live_textures() == 0u);
        rhi.shutdown();
    }

    // 7e: Always-running end-to-end MvPixiBridge + MvSceneExtractor + MvDeko3dRenderer
    //     Creates & drops ShowInfo-sized (745x23) dynamic canvases WITHOUT JS_RunGC!
    {
        TempDir tmp("vram_reclaim_bridge");
        std::error_code ec;
        fs::create_directories(tmp.path / "data", ec);
        {
            std::ofstream ofs(tmp.path / "data" / "System.json", std::ios::binary);
            ofs << R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})";
        }
        vfs::RpgmvVfs vfs;
        std::string err;
        CHECK_MSG(vfs.mount(tmp.path.string(), err), err);

        MvBridgeConfig bcfg{};
        bcfg.vfs = &vfs;
        MvPixiBridge bridge;
        CHECK_MSG(bridge.init(bcfg, err), err);

        rhi::Deko3dBackend rhi;
        CHECK_MSG(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/true, err), err);
        MvDeko3dRenderer renderer;
        CHECK(renderer.init(rhi, pal));

        const char* stage_js = R"JS(
          (function() {
            globalThis.__stage = new PIXI.Container();
            globalThis.__makePopup = function(y) {
              var c = document.createElement('canvas');
              c.width = 745; c.height = 23;
              var ctx = c.getContext('2d');
              if (ctx.canvas !== c) throw new Error('ctx.canvas WeakRef mismatch');
              ctx.fillStyle = '#ffffff';
              ctx.fillRect(0, 0, 745, 23);
              var sp = new PIXI.Sprite(new PIXI.Texture(new PIXI.BaseTexture(c)));
              sp.x = 0;
              sp.y = y;
              return sp;
            };
            for (var i = 0; i < 8; ++i) {
              __stage.addChild(__makePopup(i * 24));
            }
          })();
        )JS";
        CHECK_MSG(bridge.eval_code(stage_js, "<vram_e2e_stage>", err), err);

        auto extract_and_render = [&](bool force_hold, MvRenderFrame& out_frame) {
            out_frame.clear();
            if (force_hold) {
                out_frame.hold_previous_frame = true;
            } else {
                JSContext* ctx = bridge.context();
                JSValue global = JS_GetGlobalObject(ctx);
                JSValue stage = JS_GetPropertyStr(ctx, global, "__stage");
                CHECK(MvSceneExtractor::extract(bridge, stage, kMvLogicalW, kMvLogicalH, out_frame));
                JS_FreeValue(ctx, stage);
                JS_FreeValue(ctx, global);
            }
            bridge.take_destroyed_surfaces(out_frame.destroyed_surfaces);
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(out_frame, no_cursor));
            rhi.end_frame();
        };

        // Upload 8 ShowInfo-sized 745x23 canvases into Deko3dBackend
        MvRenderFrame f1{};
        extract_and_render(/*force_hold=*/false, f1);
        CHECK(renderer.cached_surface_count() == 8u);
        CHECK(rhi.live_textures() == 8u);
        CHECK(rhi.dynamic_vram_bytes() > 0u);

        // Drop all 8 references in JS WITHOUT calling JS_RunGC -> immediately reclaimed on next frame!
        CHECK_MSG(bridge.eval_code(
            "while (__stage.children.length > 0) __stage.removeChild(__stage.children[0]);",
            "<vram_e2e_drop1>", err), err);
        MvRenderFrame f2{};
        extract_and_render(/*force_hold=*/false, f2);
        CHECK(f2.destroyed_surfaces.size() == 8u);
        CHECK(renderer.stats().destroyed_reclaims == 8u);
        CHECK(renderer.cached_surface_count() == 0u);
        CHECK(rhi.live_textures() == 0u);
        CHECK(rhi.dynamic_vram_bytes() == 0u);
        CHECK(renderer.stats().idle_prunes == 0u);

        // Repeat with 4 canvases dropped onto a `hold_previous_frame = true` frame!
        CHECK_MSG(bridge.eval_code(
            "for (var i = 0; i < 4; ++i) __stage.addChild(__makePopup(i * 24));",
            "<vram_e2e_add2>", err), err);
        MvRenderFrame f3{};
        extract_and_render(/*force_hold=*/false, f3);
        CHECK(renderer.cached_surface_count() == 4u);
        CHECK(rhi.live_textures() == 4u);

        CHECK_MSG(bridge.eval_code(
            "while (__stage.children.length > 0) __stage.removeChild(__stage.children[0]);",
            "<vram_e2e_drop2>", err), err);
        MvRenderFrame f4{};
        extract_and_render(/*force_hold=*/true, f4);
        CHECK(f4.hold_previous_frame);
        CHECK(f4.destroyed_surfaces.size() == 4u);
        CHECK(renderer.stats().destroyed_reclaims == 12u);
        CHECK(renderer.cached_surface_count() == 0u);
        CHECK(rhi.live_textures() == 0u);
        CHECK(rhi.dynamic_vram_bytes() == 0u);
        CHECK(renderer.stats().idle_prunes == 0u);

        CHECK_MSG(bridge.js_error_count() == 0u, bridge.last_error());
        bridge.shutdown();
        renderer.shutdown();
        rhi.wait_idle();
        CHECK(rhi.live_textures() == 0u);
        rhi.shutdown();
    }

    // 7f: Real-asset MvRuntime + MvDeko3dRenderer end-to-end dynamic `Bitmap(745, 23)` reclamation
    //     WITHOUT calling JS_RunGC (normal frame AND hold_previous_frame == true)
    const fs::path sample = fs::path(WINTER_SOURCE_DIR) / "\xE6\xA0\xB7\xE6\x9C\xAC" / "clean_v104";
    if (fs::is_regular_file(sample / "data" / "System.json")) {
        TempDir tmp("vram_reclaim_real");
        vfs::RpgmvVfs vfs;
        std::string err;
        CHECK_MSG(vfs.mount(sample.string(), err), err);
        CHECK(vfs.preload_data_files());

        platform::SharedFontService fonts;
        (void)fonts.init();

        MvSaveStore save_store((tmp.path / "save").string());
        MvRuntimeConfig rcfg{};
        rcfg.vfs = &vfs;
        rcfg.save = &save_store;
        rcfg.cjk_fallback_fonts = fonts.ui_font_chain();
        rcfg.nintendo_ext_font = fonts.nintendo_ext_font();
        rcfg.full_ram_mode = true;

        MvRuntime rt;
        CHECK_MSG(rt.init(rcfg, err), err);

        rhi::Deko3dBackend rhi;
        CHECK_MSG(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/true, err), err);
        MvDeko3dRenderer renderer;
        CHECK(renderer.init(rhi, pal));

        // Step past MadeWithMv boot until Map017 (title map) renders cleanly
        MvRenderFrame frame{};
        bool got_live_scene = false;
        for (int i = 0; i < 240; ++i) {
            rt.step_frame();
            if (rt.extract_frame(frame, /*allow_gpu_hold=*/true) && !frame.hold_previous_frame &&
                !frame.commands.empty()) {
                CHECK(rhi.begin_frame(pal.black_pure));
                CHECK(renderer.render_frame(frame, no_cursor));
                rhi.end_frame();
                if (rt.current_map_id() == 17) {
                    got_live_scene = true;
                    break;
                }
            }
        }
        CHECK_MSG(got_live_scene, "Failed to reach Map017 for real-asset VRAM reclamation test");

        // Flush any residual startup destroyed_surfaces before taking steady baseline
        for (int i = 0; i < 4; ++i) {
            rt.step_frame();
            CHECK(rt.extract_frame(frame, /*allow_gpu_hold=*/true));
            CHECK(rhi.begin_frame(pal.black_pure));
            CHECK(renderer.render_frame(frame, no_cursor));
            rhi.end_frame();
        }

        const std::size_t base_cached = renderer.cached_surface_count();
        const std::size_t base_live = rhi.live_textures();
        const std::size_t base_vram = rhi.dynamic_vram_bytes();
        const std::uint64_t base_reclaims = renderer.stats().destroyed_reclaims;
        const std::uint64_t base_prunes = renderer.stats().idle_prunes;

        // Create 10 ShowInfo-sized (745x23) dynamic Bitmaps, attach as Sprites to Scene_Title, render
        CHECK_MSG(rt.eval_script(
            "(function(){"
            " globalThis.__vramPopups = [];"
            " for (var i = 0; i < 10; ++i) {"
            "   var bmp = new Bitmap(745, 23);"
            "   bmp.fillAll('#224466');"
            "   var sp = new Sprite(bmp);"
            "   sp.x = 0; sp.y = i * 24;"
            "   SceneManager._scene.addChild(sp);"
            "   globalThis.__vramPopups.push(sp);"
            " }"
            "})()", err), err);
        rt.step_frame();
        CHECK(rt.extract_frame(frame, /*allow_gpu_hold=*/true));
        CHECK(!frame.hold_previous_frame);
        CHECK(rhi.begin_frame(pal.black_pure));
        CHECK(renderer.render_frame(frame, no_cursor));
        rhi.end_frame();

        CHECK_MSG(renderer.cached_surface_count() >= base_cached + 10u,
                  "Expected 10 uploaded ShowInfo Bitmap surfaces in MvDeko3dRenderer");
        CHECK_MSG(rhi.live_textures() >= base_live + 10u,
                  "Expected 10 uploaded ShowInfo GPU textures in Deko3dBackend");
        CHECK(rhi.dynamic_vram_bytes() > base_vram);

        // Detach & drop all 10 ShowInfo Sprites/Bitmaps WITHOUT calling JS_RunGC!
        CHECK_MSG(rt.eval_script(
            "(function(){"
            " var arr = globalThis.__vramPopups;"
            " for (var i = 0; i < arr.length; ++i) {"
            "   SceneManager._scene.removeChild(arr[i]);"
            "   arr[i].bitmap = null;"
            " }"
            " globalThis.__vramPopups = null;"
            "})()", err), err);
        rt.step_frame();
        CHECK(rt.extract_frame(frame, /*allow_gpu_hold=*/true));
        CHECK(!frame.hold_previous_frame);
        CHECK_MSG(frame.destroyed_surfaces.size() >= 10u,
                  "Expected >=10 destroyed_surfaces without JS_RunGC, got " +
                      std::to_string(frame.destroyed_surfaces.size()));
        CHECK(rhi.begin_frame(pal.black_pure));
        CHECK(renderer.render_frame(frame, no_cursor));
        rhi.end_frame();

        CHECK_MSG(renderer.stats().destroyed_reclaims >= base_reclaims + 10u,
                  "MvDeko3dRenderer did not immediately reclaim destroyed ShowInfo surfaces!");
        CHECK_MSG(renderer.cached_surface_count() <= base_cached,
                  "cached_surface_count did not drop immediately: " +
                      std::to_string(renderer.cached_surface_count()) + " vs base " +
                      std::to_string(base_cached));
        CHECK_MSG(rhi.live_textures() <= base_live,
                  "rhi.live_textures() did not drop immediately: " +
                      std::to_string(rhi.live_textures()) + " vs base " + std::to_string(base_live));
        CHECK_MSG(rhi.dynamic_vram_bytes() <= base_vram,
                  "rhi.dynamic_vram_bytes() did not drop immediately!");
        CHECK(renderer.stats().idle_prunes == base_prunes);

        // Second burst: create 6 ShowInfo Bitmaps, upload, drop WITHOUT JS_RunGC, reclaim on
        // a `hold_previous_frame == true` transition frame!
        CHECK_MSG(rt.eval_script(
            "(function(){"
            " globalThis.__vramPopups = [];"
            " for (var i = 0; i < 6; ++i) {"
            "   var bmp = new Bitmap(745, 23);"
            "   bmp.fillAll('#664422');"
            "   var sp = new Sprite(bmp);"
            "   sp.x = 0; sp.y = i * 24;"
            "   SceneManager._scene.addChild(sp);"
            "   globalThis.__vramPopups.push(sp);"
            " }"
            "})()", err), err);
        rt.step_frame();
        CHECK(rt.extract_frame(frame, /*allow_gpu_hold=*/true));
        CHECK(rhi.begin_frame(pal.black_pure));
        CHECK(renderer.render_frame(frame, no_cursor));
        rhi.end_frame();
        CHECK(renderer.cached_surface_count() >= base_cached + 6u);
        CHECK(rhi.live_textures() >= base_live + 6u);

        CHECK_MSG(rt.eval_script(
            "(function(){"
            " var arr = globalThis.__vramPopups;"
            " for (var i = 0; i < arr.length; ++i) {"
            "   SceneManager._scene.removeChild(arr[i]);"
            "   arr[i].bitmap = null;"
            " }"
            " globalThis.__vramPopups = null;"
            " SceneManager._nextScene = {};"
            "})()", err), err);
        MvRenderFrame f_hold{};
        CHECK(rt.extract_frame(f_hold, /*allow_gpu_hold=*/true));
        CHECK_MSG(rt.eval_script("SceneManager._nextScene = null;", err), err);
        CHECK(f_hold.hold_previous_frame);
        CHECK(f_hold.destroyed_surfaces.size() >= 6u);

        CHECK(rhi.begin_frame(pal.black_pure));
        CHECK(renderer.render_frame(f_hold, no_cursor));
        rhi.end_frame();

        CHECK(renderer.cached_surface_count() <= base_cached);
        CHECK(rhi.live_textures() <= base_live);
        CHECK(rhi.dynamic_vram_bytes() <= base_vram);
        CHECK(renderer.stats().idle_prunes == base_prunes);
        CHECK(rhi.missing_texture_draw_count() == 0u);
        CHECK_MSG(rt.js_error_count() == 0u, rt.last_error());

        rt.shutdown();
        renderer.shutdown();
        rhi.wait_idle();
        CHECK(rhi.live_textures() == 0u);
        rhi.shutdown();
        fonts.shutdown();
    }

    std::printf("[TEST] MvDeko3dRenderer immediate GPU texture reclamation (normal + hold + guards + e2e) OK\n");
}

// ---------------------------------------------------------------------------
// 8. Wave 11 Territory 3 Reliability Hardening (B6, A5, B7 resume, B9, B12, B13d)
// ---------------------------------------------------------------------------
void test_wave11_reliability_hardening() {
    // 8a. B6 pure epoch resolver: valid OS clock, fallback (< 1700000000000LL), explicit override
    {
        static_assert(WinterApp::resolve_initial_epoch_ms(0u, 1770000000000LL) == 1770000000000ULL);
        static_assert(WinterApp::resolve_initial_epoch_ms(0u, 1700000000000LL) == 1700000000000ULL);
        static_assert(WinterApp::resolve_initial_epoch_ms(0u, 1699999999999LL) ==
                      WinterApp::kFallbackEpochMs);
        static_assert(WinterApp::resolve_initial_epoch_ms(0u, 0LL) == WinterApp::kFallbackEpochMs);
        static_assert(WinterApp::resolve_initial_epoch_ms(0u, -5000LL) == WinterApp::kFallbackEpochMs);
        static_assert(WinterApp::resolve_initial_epoch_ms(1812345678000ULL, 1770000000000LL) ==
                      1812345678000ULL);
        static_assert(WinterApp::resolve_initial_epoch_ms(12345ULL, 1770000000000LL) == 12345ULL);
    }

    const fs::path sample = fs::path(WINTER_SOURCE_DIR) / "\xE6\xA0\xB7\xE6\x9C\xAC" / "clean_v104";
    if (!fs::is_regular_file(sample / "data" / "System.json")) {
        std::printf("[TEST] Skipping real-asset Wave 11 WinterApp checks (clean_v104 absent)\n");
        return;
    }

    TempDir tmp("wave11_harden");
    const std::string save_dir = (tmp.path / "save").string();
    const platform::InputFrame idle{};
    std::string err;

    auto boot_to_steady_map17 = [&](WinterApp& app) {
        for (int i = 0; i < 180; ++i) {
            CHECK(app.tick_once(1.0f / 60.0f, idle));
            if (app.runtime().current_map_id() == 17) break;
        }
        CHECK(app.runtime().current_map_id() == 17);
        app.set_host_forced_frame_cpu_us_for_test(8'000u);
        for (int i = 0; i < 40 && app.lifecycle().is_cpu_boost_active(); ++i) {
            CHECK(app.tick_once(1.0f / 60.0f, idle));
        }
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == '0');
    };

    // 8b. B6 real-asset OS wall-clock seeding (initial_epoch_ms == 0) + monotonic reboot saves
    {
        const auto wall_now_ms = static_cast<std::int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        const std::uint64_t expected_seed = WinterApp::resolve_initial_epoch_ms(0u, wall_now_ms);

        WinterApp app_wall;
        WinterAppOptions opts{};
        opts.data_dir_override = sample.string();
        opts.save_dir_override = save_dir;
        opts.enable_usb_telemetry = false;
        opts.initial_epoch_ms = 0u;
        CHECK_MSG(app_wall.init(opts, err), err);
        std::string date_now_s;
        CHECK_MSG(app_wall.runtime().eval_to_string("String(Math.floor(Date.now()))", date_now_s, err),
                  err);
        const std::uint64_t js_now_ms = std::strtoull(date_now_s.c_str(), nullptr, 10);
        const std::uint64_t diff_ms =
            (js_now_ms >= expected_seed) ? (js_now_ms - expected_seed) : (expected_seed - js_now_ms);
        CHECK_MSG(diff_ms < 60'000ULL,
                  "Default initial_epoch_ms=0 did not seed Date.now() from OS wall clock: js=" +
                      date_now_s + " expected~=" + std::to_string(expected_seed));
        app_wall.shutdown();
    }

    // Monotonic reboot test: Session 1 plays longer at earlier wall clock & saves Slot 1;
    // Session 2 plays shorter at later wall clock (+1h) & saves Slot 2 -> latestSavefileId() == 2!
    {
        WinterApp s1;
        WinterAppOptions o1{};
        o1.data_dir_override = sample.string();
        o1.save_dir_override = save_dir;
        o1.enable_usb_telemetry = false;
        o1.initial_epoch_ms = 1780000000000ULL;
        CHECK_MSG(s1.init(o1, err), err);
        boot_to_steady_map17(s1);
        for (int i = 0; i < 60; ++i) CHECK(s1.tick_once(1.0f / 60.0f, idle));
        CHECK_MSG(s1.runtime().eval_script(
            "if (!DataManager.saveGameWithoutRescue(1)) throw new Error('s1 save1');", err), err);
        s1.shutdown();

        WinterApp s2;
        WinterAppOptions o2{};
        o2.data_dir_override = sample.string();
        o2.save_dir_override = save_dir;
        o2.enable_usb_telemetry = false;
        o2.initial_epoch_ms = 1780003600000ULL; // +1 hour after reboot, much shorter session!
        CHECK_MSG(s2.init(o2, err), err);
        for (int i = 0; i < 60; ++i) {
            CHECK(s2.tick_once(1.0f / 60.0f, idle));
            std::string ready;
            if (s2.runtime().eval_to_string("($dataSystem && $gameSystem) ? '1' : '0'", ready, err) &&
                ready == "1") {
                break;
            }
        }
        CHECK_MSG(s2.runtime().eval_script(
            "if (!DataManager.saveGameWithoutRescue(2)) throw new Error('s2 save2');", err), err);
        std::string mono_chk;
        CHECK_MSG(s2.runtime().eval_to_string(
            "(function(){"
            " var g = DataManager.loadGlobalInfo();"
            " var latest = DataManager.latestSavefileId();"
            " var ok = !!(g && g[1] && g[2] && g[2].timestamp > g[1].timestamp && latest === 2);"
            " return (ok ? '1' : '0') + ':' + latest;"
            "})()", mono_chk, err), err);
        CHECK_MSG(mono_chk == "1:2",
                  "B6 monotonic reboot save timestamp check failed: " + mono_chk);
        s2.shutdown();
    }

    // 8c. A5 + B7 Resume + B9 Deferred Commit + B12 Snap Boost + B13d Unready Delta in WinterApp
    UsbTelemetry::instance().reset_for_test();
    WinterApp app;
    WinterAppOptions opts{};
    opts.data_dir_override = sample.string();
    opts.save_dir_override = (tmp.path / "save2").string();
    opts.error_log_override = (tmp.path / "last_error.log").string();
    opts.enable_usb_telemetry = true;
    CHECK_MSG(app.init(opts, err), err);
    boot_to_steady_map17(app);

    // 8c-1. A5: Dock/Undock preserves live VRAM surfaces AND forces allow_gpu_hold = false
    {
        const std::size_t cached_before = app.mv_renderer().cached_surface_count();
        const std::size_t live_before = app.rhi().live_textures();
        const std::uint64_t recr_before = app.mv_renderer().stats().texture_recreations;
        const std::uint64_t held_before = app.mv_renderer().stats().held_frames;
        CHECK(cached_before > 0u && live_before > 0u);

        // Trigger dock hotplug (720p -> 1080p) while steady & verify live VRAM surfaces survive
        // AND allow_gpu_hold is forced false so the first frame submits freshly!
        app.lifecycle().set_host_docked(true);
        CHECK(app.tick_once(1.0f / 60.0f, idle));

        CHECK_MSG(!app.last_extract_allowed_gpu_hold(),
                  "A5 dock hotplug frame must force allow_gpu_hold = false");
        CHECK_MSG(app.mv_renderer().cached_surface_count() >= cached_before,
                  "A5 dock hotplug nuked live VRAM surfaces!");
        CHECK_MSG(app.rhi().live_textures() >= live_before,
                  "A5 dock hotplug destroyed live GPU textures!");
        CHECK_MSG(app.mv_renderer().stats().texture_recreations == recr_before,
                  "A5 dock hotplug caused unnecessary texture recreations!");
        CHECK_MSG(app.mv_renderer().stats().held_frames == held_before,
                  "A5 dock hotplug frame must submit freshly instead of holding previous frame!");

        // Next steady frame returns to normal allow_gpu_hold = true
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.last_extract_allowed_gpu_hold());

        // Undock back to 720p even while a real scene transition is pending (Scene_Map busy
        // prevents changeScene() from overwriting _scene, proving hotplug overrides GPU hold!)
        CHECK_MSG(app.runtime().eval_script(
            "globalThis.__w11OrigBusy = SceneManager._scene.isBusy;"
            "SceneManager._scene.isBusy = function(){ return true; };"
            "SceneManager._nextScene = Object.create(Scene_Map.prototype);", err), err);
        const std::uint64_t held_before_undock = app.mv_renderer().stats().held_frames;
        app.lifecycle().set_host_docked(false);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK_MSG(app.runtime().eval_script(
            "SceneManager._nextScene = null;"
            "SceneManager._scene.isBusy = globalThis.__w11OrigBusy;", err), err);
        CHECK(!app.last_extract_allowed_gpu_hold());
        CHECK(app.mv_renderer().stats().held_frames == held_before_undock);
        CHECK(app.mv_renderer().cached_surface_count() >= cached_before);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.last_extract_allowed_gpu_hold());
    }

    // 8c-2. B7 Resume + Focus-Regain: notifies UsbTelemetry::notify_resume() & forces allow_gpu_hold=false
    {
        const std::uint64_t rgen0 = UsbTelemetry::instance().resume_generation();
        app.lifecycle().set_host_focused(false);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(UsbTelemetry::instance().resume_generation() == rgen0);

        // Focus regain WITHOUT sleep resume_generation bump
        app.lifecycle().set_host_focused(true);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK_MSG(UsbTelemetry::instance().resume_generation() == rgen0 + 1u,
                  "Focus regain must call UsbTelemetry::notify_resume()");
        CHECK_MSG(!app.last_extract_allowed_gpu_hold(),
                  "Focus regain frame must force allow_gpu_hold = false");
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.last_extract_allowed_gpu_hold());

        // Sleep resume (resume_generation bump while focused)
        const std::uint64_t rgen1 = UsbTelemetry::instance().resume_generation();
        app.lifecycle().trigger_host_resume_for_test();
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK_MSG(UsbTelemetry::instance().resume_generation() == rgen1 + 1u,
                  "Sleep resume must call UsbTelemetry::notify_resume()");
        CHECK_MSG(!app.last_extract_allowed_gpu_hold(),
                  "Sleep resume frame must force allow_gpu_hold = false");
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(app.last_extract_allowed_gpu_hold());
    }

    // 8c-3. B9 Deferred Commit Integration: multi-file overwrite -> 1 commit/frame + focus-loss flush
    {
        CHECK(app.save_store() != nullptr);
        CHECK(app.save_store()->deferred_commit());
        CHECK(!app.save_store()->has_pending_commit());

        const std::size_t writes0 = app.save_store()->write_count();
        const std::size_t commits0 = app.save_store()->commit_count();
        // Schedule a real multi-file MV save inside a single step_frame() tick (writes file3 + global)
        CHECK_MSG(app.runtime().eval_script(
            "setTimeout(function(){"
            " if (!DataManager.saveGameWithoutRescue(3)) throw new Error('b9 save3');"
            " StorageManager.save(0, JSON.stringify({cfg: 42}));"
            "}, 0);", err), err);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK_MSG(app.save_store()->write_count() >= writes0 + 3u,
                  "Expected >=3 atomic file writes (file3 + global + config)");
        CHECK_MSG(app.save_store()->commit_count() == commits0 + 1u,
                  "B9 must coalesce all writes within 1 frame into exactly 1 NAND commit! got delta=" +
                      std::to_string(app.save_store()->commit_count() - commits0));
        CHECK(!app.save_store()->has_pending_commit());

        // Focus-loss synchronous flush: pending commit dirtied before suspend MUST flush immediately!
        const std::size_t commits_fl = app.save_store()->commit_count();
        CHECK_MSG(app.runtime().eval_script(
            "StorageManager.save(4, JSON.stringify({focus_loss: 1}));", err), err);
        CHECK(app.save_store()->has_pending_commit());
        CHECK(app.save_store()->commit_count() == commits_fl);

        app.lifecycle().set_host_focused(false);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK_MSG(!app.save_store()->has_pending_commit(),
                  "Focus loss must synchronously flush pending save commit!");
        CHECK_MSG(app.save_store()->commit_count() == commits_fl + 1u,
                  "Focus loss must execute exactly 1 pending commit!");

        app.lifecycle().set_host_focused(true);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
    }

    // 8c-4. B12: SceneManager.snapForBackground 'S' boost in WinterApp (normal + throwing balance)
    {
        app.set_host_forced_frame_cpu_us_for_test(8'000u);
        const std::uint64_t en0 = app.lifecycle().cpu_boost_enable_count();
        const std::uint64_t dis0 = app.lifecycle().cpu_boost_disable_count();
        CHECK_MSG(app.runtime().eval_script(
            "setTimeout(function(){ SceneManager._nextScene = null; SceneManager.snapForBackground(); }, 0);",
            err), err);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == '0');
        CHECK(app.last_step_scope_boost_reason() == 'S');
        CHECK(app.lifecycle().cpu_boost_enable_count() == en0 + 1u);
        CHECK(app.lifecycle().cpu_boost_disable_count() == dis0 + 1u);

        // Throwing snapForBackground in WinterApp still releases boost cleanly
        const std::uint64_t en1 = app.lifecycle().cpu_boost_enable_count();
        const std::uint64_t dis1 = app.lifecycle().cpu_boost_disable_count();
        CHECK_MSG(app.runtime().eval_script(
            "(function(){"
            " var orig = SceneManager.snap;"
            " SceneManager.snap = function() { throw new Error('app_snap_boom'); };"
            " try { SceneManager.snapForBackground(); } catch (e) {}"
            " SceneManager.snap = orig;"
            "})()", err), err);
        CHECK(!app.lifecycle().is_cpu_boost_active());
        CHECK(app.active_boost_reason() == '0');
        CHECK(app.lifecycle().cpu_boost_enable_count() == en1 + 1u);
        CHECK(app.lifecycle().cpu_boost_disable_count() == dis1 + 1u);
    }

    // 8c-5. B13d: Live skipped_unready_texture_draws per-window delta in [SPIKE] & [PERF]
    {
        UsbTelemetry::instance().reset_for_test();
        UsbTelemetry::instance().set_enabled(true);
        const std::uint64_t ur_base = app.mv_renderer().stats().skipped_unready_texture_draws;

        // Attach an oversized Bitmap (2500x2600 = 26 MiB > 22 MiB Full-RAM staging budget) so
        // Deko3dBackend defers its upload and skips drawing it on Frame 0 (gpu_ready == false).
        CHECK_MSG(app.runtime().eval_script(
            "(function(){"
            " var bmp = new Bitmap(2500, 2600);"
            " bmp.fillRect(0, 0, 16, 16, '#ffffff');"
            " var sp = new Sprite(bmp);"
            " SceneManager._scene.addChild(sp);"
            " globalThis.__w11HugeSprite = sp;"
            "})()", err), err);
        app.set_host_forced_frame_cpu_us_for_test(24'000u);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        const std::uint64_t ur_after = app.mv_renderer().stats().skipped_unready_texture_draws;
        CHECK_MSG(ur_after > ur_base,
                  "Expected oversized deferred Bitmap to trigger >=1 skipped_unready_texture_draws");

        const std::string spike_logs = UsbTelemetry::instance().format_logs_jsonl(false);
        const std::string expected_ur = "ur=" + std::to_string(ur_after - ur_base);
        CHECK_MSG(spike_logs.find("SPIKE") != std::string::npos &&
                      spike_logs.find(expected_ur) != std::string::npos,
                  "B13d [SPIKE] missing non-zero " + expected_ur + "; logs=" + spike_logs);

        // Detach huge sprite & emit current [PERF] window -> must carry non-zero per-window ur delta!
        CHECK_MSG(app.runtime().eval_script(
            "if (globalThis.__w11HugeSprite) {"
            "  SceneManager._scene.removeChild(globalThis.__w11HugeSprite);"
            "  globalThis.__w11HugeSprite.bitmap = null;"
            "  globalThis.__w11HugeSprite = null;"
            "}", err), err);
        app.set_host_forced_frame_cpu_us_for_test(8'000u);
        app.advance_host_wall_clock_for_test(1.1f);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        const std::string perf_logs1 = UsbTelemetry::instance().format_logs_jsonl(false);
        CHECK_MSG(perf_logs1.find("PERF") != std::string::npos &&
                      perf_logs1.find("ur=") != std::string::npos &&
                      perf_logs1.find(expected_ur) != std::string::npos,
                  "B13d [PERF] window 1 missing " + expected_ur + "; logs=" + perf_logs1);

        // Next clean [PERF] window must reset delta back to ur=0!
        UsbTelemetry::instance().reset_for_test();
        UsbTelemetry::instance().set_enabled(true);
        app.advance_host_wall_clock_for_test(1.1f);
        CHECK(app.tick_once(1.0f / 60.0f, idle));
        const std::string perf_logs2 = UsbTelemetry::instance().format_logs_jsonl(false);
        CHECK_MSG(perf_logs2.find("PERF") != std::string::npos &&
                      perf_logs2.find("ur=0") != std::string::npos,
                  "B13d [PERF] window 2 did not reset unready delta to ur=0; logs=" + perf_logs2);
    }

    // 8c-6. B9 shutdown() synchronous flush: pending commit dirtied right before exit MUST commit!
    {
        const std::size_t commits_sd = app.save_store()->commit_count();
        CHECK_MSG(app.runtime().eval_script(
            "StorageManager.save(5, JSON.stringify({shutdown_flush: 1}));", err), err);
        CHECK(app.save_store()->has_pending_commit());
        CHECK(app.save_store()->commit_count() == commits_sd);
        app.shutdown();
        CHECK_MSG(app.last_shutdown_save_commit_count() == commits_sd + 1u,
                  "B9 shutdown() did not synchronously flush pending save commit!");
        CHECK(app.last_shutdown_live_textures() == 0u);
    }

    UsbTelemetry::instance().reset_for_test();
    std::printf("[TEST] Wave 11 reliability hardening (B6, A5, B7 resume, B9, B12, B13d) OK\n");
}

} // namespace

int main() {
    test_switch_ui_skin();
    test_input_fusion_all_mechanics();
    test_input_fusion_passthrough_and_transitions();
    test_input_fusion_hover_ce_and_shortcuts();
    test_gamepad_overlay();
    test_ux_b_zl_x_y_and_hud_anti_flicker();
    test_applet_lifecycle_cpu_boost();
    test_telemetry_formatting_and_short_url();
    test_renderer_immediate_vram_reclamation();
    test_winter_app_missing_data_and_soak();
    test_winter_app_unified_boost_and_telemetry();
    test_wave11_reliability_hardening();
    if (g_failures > 0) {
        std::fprintf(stderr, "[TEST] WinterAppTests FAILED (%d failures)\n", g_failures);
        return 1;
    }
    std::printf("[TEST] All WinterAppTests passed!\n");
    return 0;
}
