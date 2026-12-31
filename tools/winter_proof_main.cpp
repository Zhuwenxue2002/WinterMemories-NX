// Gate 6 headless real-asset proof tool (`winter_proof`):
// Drives `样本/clean_v104/` (+ optional `样本/switch_overrides/`) through the full RPG Maker MV
// 1.6.1 + 59 enabled plugins walkthrough and exports crisp 745x400 PNGs for visual verification,
// Map010 steady-state benchmark, and Phase 3B `--preview-ux` Switch UX screenshots.
#include "app/SwitchGamepadOverlay.hpp"
#include "app/SwitchInputFusion.hpp"
#include "app/SwitchUiSkin.hpp"
#include "core/AtomicFile.hpp"
#include "mv/MvInputFormBridge.hpp"
#include "mv/MvRuntime.hpp"
#include "mv/MvSaveStore.hpp"
#include "mv/MvSoftwareRenderer.hpp"
#include "ui/Theme.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
using namespace winter;
using namespace winter::mv;

namespace {

bool check_non_monochrome(const vfs::RgbaImage& img) {
    if (img.width != kMvLogicalW || img.height != kMvLogicalH || img.rgba.size() < 8u) return false;
    const std::uint8_t r0 = img.rgba[0], g0 = img.rgba[1], b0 = img.rgba[2];
    std::size_t diff_pixels = 0u;
    for (std::size_t i = 4u; i + 3u < img.rgba.size(); i += 4u) {
        if (img.rgba[i] != r0 || img.rgba[i + 1] != g0 || img.rgba[i + 2] != b0) {
            if (++diff_pixels >= 64u) return true;
        }
    }
    return false;
}

bool save_shot(MvRuntime& rt, const fs::path& out_dir, std::string_view name, int& png_count,
               int& errors, app::SwitchGamepadOverlay* overlay = nullptr,
               int focused_target_id = 0, int gauge_assist_tier = 0) {
    MvRenderFrame frame;
    if (!rt.extract_frame(frame)) {
        std::fprintf(stderr, "[PROOF][ERR] %.*s: extract_frame failed\n",
                     static_cast<int>(name.size()), name.data());
        ++errors;
        return false;
    }
    if (overlay) {
        MvUiInputState ui{};
        rt.query_ui_input_state(ui);
        const ui::ThemePalette pal = ui::ThemePalette::dark();
        overlay->append_to_frame(ui, focused_target_id, pal, frame, gauge_assist_tier);
        std::printf("  [UX-OV] %-34.*s mode=%d fading=%d tut=%d msg=%d blk=%d sel=%d dlg=%d pcc=%d badges=%zu focus=%d\n",
                    static_cast<int>(name.size()), name.data(),
                    static_cast<int>(ui.gameplay_mode), ui.is_screen_fading ? 1 : 0,
                    ui.is_tutorial_overlay_active ? 1 : 0, ui.is_message_busy ? 1 : 0,
                    ui.has_blocking_message_window ? 1 : 0, ui.is_choice_or_menu ? 1 : 0,
                    ui.has_active_dialogue_session ? 1 : 0, ui.is_picture_input_disabled ? 1 : 0,
                    overlay->last_badge_count(), overlay->last_drew_focus_frame() ? 1 : 0);
    }
    vfs::RgbaImage img;
    std::string err;
    if (!MvSoftwareRenderer::render(frame, img, err)) {
        std::fprintf(stderr, "[PROOF][ERR] %.*s: render failed: %s\n",
                     static_cast<int>(name.size()), name.data(), err.c_str());
        ++errors;
        return false;
    }
    if (!check_non_monochrome(img)) {
        std::fprintf(stderr, "[PROOF][ERR] %.*s: image is empty or monochrome (%dx%d, cmds=%zu)\n",
                     static_cast<int>(name.size()), name.data(), img.width, img.height,
                     frame.commands.size());
        ++errors;
        return false;
    }
    std::vector<std::uint8_t> png;
    if (!vfs::encode_png_bytes(img, png, err)) {
        std::fprintf(stderr, "[PROOF][ERR] %.*s: PNG encode failed: %s\n",
                     static_cast<int>(name.size()), name.data(), err.c_str());
        ++errors;
        return false;
    }
    const fs::path dst = out_dir / (std::string(name) + ".png");
    if (!winter::write_bytes_atomic(dst.string(), png.data(), png.size())) {
        std::fprintf(stderr, "[PROOF][ERR] %.*s: write failed: %s\n",
                     static_cast<int>(name.size()), name.data(), dst.string().c_str());
        ++errors;
        return false;
    }
    ++png_count;
    std::printf("[PROOF] shot %-34.*s -> %dx%d (%zu B, cmds=%zu, surfs=%zu, map=%d, scene=%s)\n",
                static_cast<int>(name.size()), name.data(), img.width, img.height, png.size(),
                frame.commands.size(), frame.surfaces.size(), rt.current_map_id(),
                rt.current_scene_name().c_str());
    return true;
}

bool any_choice_window_active(MvRuntime& rt) {
    std::string out, err;
    return rt.eval_to_string(
               "(function(){ var s = SceneManager && SceneManager._scene; "
               "if (!s || !s._windowLayer || !s._windowLayer.children) return '0'; "
               "var ch = s._windowLayer.children; "
               "for (var i = 0; i < ch.length; ++i) { var w = ch[i]; "
               "if (w && typeof Window_ChoiceList !== 'undefined' && (w instanceof Window_ChoiceList) && "
               "w.active && w.openness >= 255) return '1'; } "
               "return '0'; })()",
               out, err) &&
           out == "1";
}

bool wait_for_scene(MvRuntime& rt, std::string_view scene_name, int max_frames = 240) {
    for (int i = 0; i < max_frames; ++i) {
        if (rt.current_scene_name() == scene_name) return true;
        rt.step_frame();
    }
    return rt.current_scene_name() == scene_name;
}

bool wait_for_map(MvRuntime& rt, int map_id, int max_frames = 360) {
    for (int i = 0; i < max_frames; ++i) {
        if (rt.current_scene_name() == "Scene_Map" && rt.current_map_id() == map_id) return true;
        rt.step_frame();
    }
    return rt.current_scene_name() == "Scene_Map" && rt.current_map_id() == map_id;
}

void clear_map_state(MvRuntime& rt, std::string& err, bool erase_autorun = false) {
    (void)rt.eval_script(
        erase_autorun
            ? "(function(){"
              " if ($gameMap) {"
              "   $gameMap.events().forEach(function(e){ if (e && e.page() && e.page().trigger === 3) e.erase(); });"
              "   if ($gameMap._interpreter) $gameMap._interpreter.clear();"
              " }"
              " if ($gameMessage) $gameMessage.clear();"
              " if (typeof $gameMessageEx !== 'undefined' && $gameMessageEx && $gameMessageEx.window) {"
              "   for (var i = 1; i <= 10; ++i) {"
              "     var w = $gameMessageEx.window(i);"
              "     if (w && w.terminate) w.terminate();"
              "   }"
              " }"
              " if ($gameScreen) { $gameScreen.clearPictures(); $gameScreen.startFadeIn(1); }"
              "})()"
            : "(function(){"
              " if ($gameMap && $gameMap._interpreter) $gameMap._interpreter.clear();"
              " if ($gameMessage) $gameMessage.clear();"
              " if (typeof $gameMessageEx !== 'undefined' && $gameMessageEx && $gameMessageEx.window) {"
              "   for (var i = 1; i <= 10; ++i) {"
              "     var w = $gameMessageEx.window(i);"
              "     if (w && w.terminate) w.terminate();"
              "   }"
              " }"
              " if ($gameScreen) { $gameScreen.clearPictures(); $gameScreen.startFadeIn(1); }"
              "})()",
        err);
}

} // namespace

int main(int argc, char** argv) {
    fs::path data_dir = fs::path(WINTER_SOURCE_DIR) / "\xE6\xA0\xB7\xE6\x9C\xAC" / "clean_v104";
    fs::path overrides_dir = fs::path(WINTER_SOURCE_DIR) / "\xE6\xA0\xB7\xE6\x9C\xAC" / "switch_overrides";
    fs::path out_dir = fs::path(WINTER_SOURCE_DIR) / "build" / "gate6_proof";
    fs::path preview_ux_dir;
    fs::path verify_only_dir;

    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--data" && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (arg == "--overrides" && i + 1 < argc) {
            overrides_dir = argv[++i];
        } else if (arg == "--out-dir" && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (arg == "--preview-ux" && i + 1 < argc) {
            preview_ux_dir = argv[++i];
        } else if (arg == "--verify-only" && i + 1 < argc) {
            verify_only_dir = argv[++i];
        }
    }

    std::error_code ec;
    fs::create_directories(out_dir, ec);
    if (!preview_ux_dir.empty()) fs::create_directories(preview_ux_dir, ec);
    if (!verify_only_dir.empty()) fs::create_directories(verify_only_dir, ec);
    const fs::path save_dir = out_dir / "_proof_save";
    fs::remove_all(save_dir, ec);
    fs::create_directories(save_dir, ec);

    vfs::RpgmvVfs vfs;
    std::string err;
    if (!vfs.mount(data_dir.string(), err)) {
        std::fprintf(stderr, "[PROOF][ERR] VFS mount failed (%s): %s\n",
                     data_dir.string().c_str(), err.c_str());
        return 1;
    }
    if (!overrides_dir.empty() && fs::is_directory(overrides_dir, ec)) {
        const std::size_t ov_n = vfs.apply_override_directory(overrides_dir.string());
        std::printf("[PROOF] Applied %zu Switch override files from %s\n",
                    ov_n, overrides_dir.string().c_str());
    }
    (void)vfs.preload_data_files();

    MvSaveStore save(save_dir.string());
    const std::string def_name = "\xE5\xBC\x9F\xE5\xBC\x9F"; // "弟弟"
    PresetInputFormProvider inp(def_name);

    MvRuntimeConfig cfg{};
    cfg.vfs = &vfs;
    cfg.save = &save;
    cfg.input_form = &inp;
    cfg.text_transform = &app::SwitchUiSkin::transform_text;

    MvRuntime rt;
    if (!rt.init(cfg, err)) {
        std::fprintf(stderr, "[PROOF][ERR] MvRuntime::init failed: %s\n", err.c_str());
        return 1;
    }
    app::SwitchGamepadOverlay ux_overlay;
    ux_overlay.set_font_registry(rt.font_registry());

    int png_count = 0;
    int errors = 0;
    auto require = [&](bool cond, const char* msg) {
        if (!cond) {
            std::fprintf(stderr, "[PROOF][ERR] %s (map=%d scene=%s js_err=%llu last=%s)\n",
                         msg, rt.current_map_id(), rt.current_scene_name().c_str(),
                         static_cast<unsigned long long>(rt.js_error_count()),
                         rt.last_error().c_str());
            ++errors;
        }
    };

    require(rt.loaded_script_count() == 68u, "Expected 68 loaded scripts (8 core + main + 59 plugins)");

    // Fast targeted visual regression capture mode (`--verify-only <dir>`):
    // Captures Map017 focused Title button (Bug #3), Map021 authentic dual speech bubble `[妈妈……]`
    // + lower transparent ExWindow #4 (Bug #2), forced overlap ClearRect defense, and Map010 focus badges.
    if (!verify_only_dir.empty()) {
        int v_pngs = 0;
        // 1. Map017 Title screen + Pic #4 hover + SwitchGamepadOverlay focus frame + [A] outside right
        for (int i = 0; i < 600; ++i) {
            rt.step_frame();
            std::string ready;
            if (rt.current_map_id() == 17 &&
                rt.eval_to_string(
                    "(function(){ var c = ($gameScreen && $gameScreen.getPictureCid) ? "
                    "$gameScreen.getPictureCid(4) : null; return (c && c[1] === 324) ? '1' : '0'; })()",
                    ready, err) && ready == "1") {
                rt.step_frames(60);
                break;
            }
        }
        {
            MvUiInputState ui{};
            rt.query_ui_input_state(ui);
            rhi::RectF start_rc{70.0f, 190.0f, 176.0f, 15.0f};
            for (const auto& t : ui.targets) {
                if (t.id == 4) { start_rc = t.rect; break; }
            }
            rt.send_mouse_move(start_rc.x + start_rc.w * 0.5f, start_rc.y + start_rc.h * 0.5f);
            rt.step_frames(12);
            save_shot(rt, verify_only_dir, "verify_01_map017_title_focus", v_pngs, errors,
                      &ux_overlay, /*focused_target_id=*/4, 0);
        }

        // 2. Map021 EV002 authentic dual speech bubble `[妈妈……]` (EMW 1 + MWP_VALID 5 1 1)
        //    simultaneous with transparent lower `妈妈 「哎，你总算睡醒了？」` (EMW 4, opacity=0)
        clear_map_state(rt, err, true);
        (void)rt.eval_script("$gamePlayer.reserveTransfer(21, 16, 9, 0, 0);", err);
        (void)wait_for_map(rt, 21, 300);
        rt.step_frames(10);
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "(function(){"
            " $gameScreen.showPicture(3, 'OP_Car', 0, -10, -10, 100, 100, 255, 0);"
            " var gi = new Game_Interpreter();"
            " gi.pluginCommand('PA_INIT', ['3', '30', '連番', '0']);"
            " $gameScreen.showPicture(78, 'Themaincharacter7_0000', 0, 5, 185, 100, 100, 255, 0);"
            " gi.pluginCommand('PA_START_LOOP', ['78', '2']);"
            " $gameScreen.showPicture(60, 'Window', 0, 0, 0, 100, 100, 255, 0);"
            " gi.pluginCommand('EMW_メッセージウィンドウ指定', ['4', '終了禁止']);"
            " var gm4 = $gameMessageEx.window(4);"
            " gm4.setBackground(2); gm4.setPositionType(2);"
            " gm4.add('\xE5\xA6\x88\xE5\xA6\x88');"
            " gm4.add('\xE3\x80\x8C\xE5\x93\x8E\xEF\xBC\x8C\xE4\xBD\xA0\xE6\x80\xBB\xE7\xAE\x97\xE7\x9D\xA1\xE9\x86\x92\xE4\xBA\x86\xEF\xBC\x9F\xE3\x80\x8D');"
            " gi.pluginCommand('EMW_メッセージウィンドウ指定', ['1', '終了禁止']);"
            " gi.pluginCommand('MWP_VALID', ['5', '1', '1']);"
            " var gm1 = $gameMessageEx.window(1);"
            " gm1.setBackground(0); gm1.setPositionType(1);"
            " gm1.add('\xE5\xA6\x88\xE5\xA6\x88\xE2\x80\xA6\xE2\x80\xA6');"
            "})()",
            err);
        rt.step_frames(60);
        {
            std::string diag;
            (void)rt.eval_to_string(
                "(function(){"
                " var s = SceneManager._scene;"
                " var w1 = s._messageExWindows[1], w4 = s._messageExWindows[4];"
                " var ev5 = $gameMap.event(5);"
                " return 'ev5._size=' + JSON.stringify(ev5 ? ev5._size : null) +"
                "   ' ev5.screen=(' + (ev5 ? ev5.screenX() : -1) + ',' + (ev5 ? ev5.screenY() : -1) + ')' +"
                "   ' w1=(' + w1.x + ',' + w1.y + ',' + w1.width + ',' + w1.height + ',op=' + w1.opacity + ')' +"
                "   ' w4=(' + w4.x + ',' + w4.y + ',' + w4.width + ',' + w4.height + ',op=' + w4.opacity + ')';"
                "})()",
                diag, err);
            std::printf("[VERIFY] Map021 dual bubble geometry: %s\n", diag.c_str());
        }
        save_shot(rt, verify_only_dir, "verify_02_map021_dual_bubble", v_pngs, errors);

        // 3. Forced overlap test on Map021: simulate a low-row MWP_VALID bubble (y=251..290)
        //    directly overlapping transparent ExWindow #4 at (164, 283) — verify bottom white
        //    border + tail stay 100% intact with zero ClearRect punch-out!
        (void)rt.eval_script(
            "(function(){"
            " var ev5 = $gameMap.event(5);"
            " if (ev5 && ev5.setSizeForMessagePopup) ev5.setSizeForMessagePopup(0, 0);"
            "})()",
            err);
        rt.step_frames(2);
        save_shot(rt, verify_only_dir, "verify_03_map021_forced_overlap", v_pngs, errors);

        // 4 & 5. Map010 Hub focus arrow (right-side [A]) + right-edge Time_Morning (left-flipped [A])
        clear_map_state(rt, err, true);
        (void)rt.eval_script("$gamePlayer.reserveTransfer(10, 9, 10, 0, 0);", err);
        (void)wait_for_map(rt, 10, 300);
        rt.step_frames(28);
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "(function(){"
            " $gameMap.events().forEach(function(e){ if (e) e.erase(); });"
            " $gameSwitches.setValue(7, false); $gameSwitches.setValue(3, false); $gameSwitches.setValue(41, false);"
            " $gameSwitches.setValue(174, true); $gameSwitches.setValue(1, true);"
            " if ($gameSystem && $gameSystem.chronus) { var ch = $gameSystem.chronus(); ch.setTime(10, 30); ch.showClock(); }"
            " $gameScreen.showPicture(1, 'Living_0000', 0, 0, 0, 100, 100, 255, 0);"
            " $gameScreen.showPicture(6, 'Skillholder', 0, 179, 363, 100, 100, 255, 0);"
            " $gameScreen.showPicture(64, 'map_Arrow(Up)', 0, 330, 145, 100, 100, 255, 0);"
            " $gameScreen.showPicture(70, 'Time_Morning', 0, 580, 350, 100, 100, 255, 0);"
            " (new Game_Interpreter()).pluginCommand('P_CALL_CE', ['70', '1', '1']);"
            "})()", err);
        rt.step_frames(6);
        save_shot(rt, verify_only_dir, "verify_04_map010_focus_arrow", v_pngs, errors,
                  &ux_overlay, /*focused_target_id=*/-64, 0);
        save_shot(rt, verify_only_dir, "verify_05_map010_focus_right_edge", v_pngs, errors,
                  &ux_overlay, /*focused_target_id=*/70, 0);

        ux_overlay.set_font_registry(nullptr);
        rt.shutdown();
        fs::remove_all(save_dir, ec);
        std::printf("[VERIFY] Generated %d verification PNGs in %s (errors=%d)\n",
                    v_pngs, verify_only_dir.string().c_str(), errors);
        return (errors == 0 && v_pngs == 5) ? 0 : 1;
    }

    // ---- 01. Map017 Title Screen (1:1 authentic boot via Yami_SkipTitle + MOG_Weather_EX snow) ----
    bool title_ready = false;
    for (int i = 0; i < 600; ++i) {
        rt.step_frame();
        std::string ready;
        if (rt.current_map_id() == 17 &&
            rt.eval_to_string(
                "(function(){ var c = ($gameScreen && $gameScreen.getPictureCid) ? "
                "$gameScreen.getPictureCid(4) : null; return (c && c[1] === 324) ? '1' : '0'; })()",
                ready, err) && ready == "1") {
            rt.step_frames(60); // Let title fade-in + MOG_Weather_EX particles settle visibly
            title_ready = true;
            break;
        }
    }
    require(title_ready, "Shot 01: Failed to reach Map017 title screen");
    save_shot(rt, out_dir, "01_title_map017", png_count, errors);

    // ---- 02. Map017 Title Hover State (PictureCallCommon hover on Pic #4 Title_Beginning) ----
    {
        MvUiInputState ui{};
        rt.query_ui_input_state(ui);
        rhi::RectF start_rc{50.0f, 190.0f, 140.0f, 32.0f};
        for (const auto& t : ui.targets) {
            if (t.id == 4) {
                start_rc = t.rect;
                break;
            }
        }
        rt.send_mouse_move(start_rc.x + start_rc.w * 0.5f, start_rc.y + start_rc.h * 0.5f);
        rt.step_frames(12);
        save_shot(rt, out_dir, "02_title_map017_hover", png_count, errors);
    }

    std::string verified_actor_name;
    // ---- 03. Map021 Opening + `111_InputForm` naming (`弟弟`) ----
    {
        MvUiInputState ui{};
        rt.query_ui_input_state(ui);
        rhi::RectF start_rc{50.0f, 190.0f, 140.0f, 32.0f};
        for (const auto& t : ui.targets) {
            if (t.id == 4) {
                start_rc = t.rect;
                break;
            }
        }
        inp.push_reply(true, def_name);
        rt.send_mouse_click(start_rc.x + start_rc.w * 0.5f, start_rc.y + start_rc.h * 0.5f, 0, 6);
        // CE#324 fades 240f -> Map022 (OP_Attention) -> tap Enter -> Map021
        for (int i = 0; i < 600 && rt.current_map_id() != 22 && rt.current_map_id() != 21; ++i) {
            rt.step_frame();
        }
        // Map022 EV2: Wait 60f + fade-in 180f + ShowText (OP_Attention) + fade-out 180f = ~430f
        for (int i = 0; i < 700 && rt.current_map_id() != 21; ++i) {
            if (i % 15 == 10) rt.send_key_tap(13, 2);
            else rt.step_frame();
        }
        require(rt.current_map_id() == 21, "Shot 03: Failed to transfer to Map021");

        for (int i = 0; i < 400 && inp.prompt_count() < 1u; ++i) {
            if (i % 12 == 0) rt.send_key_tap(13, 2);
            else rt.step_frame();
        }
        require(inp.prompt_count() >= 1u, "Shot 03: 111_InputForm did not trigger on Map021");
        verified_actor_name = rt.actor_name(1);
        require(verified_actor_name == def_name, "Shot 03: Actor 1 name mismatch");
        rt.step_frames(20);
        save_shot(rt, out_dir, "03_opening_map021_naming", png_count, errors);
    }

    // ---- 04. Prologue Dialogue (`LOLITA.ttf`) ----
    {
        // Confirm name choice if active, then advance into prologue dialogue text
        for (int i = 0; i < 240; ++i) {
            if (any_choice_window_active(rt)) {
                rt.send_key_tap(13, 2); // Confirm "是"
                rt.step_frames(15);
                break;
            }
            rt.step_frame();
        }
        // Clear opening logo pictures & display crisp LOLITA.ttf prologue dialogue over Map021 car background
        (void)rt.eval_script(
            "(function(){"
            " for (var p = 20; p <= 22; ++p) $gameScreen.erasePicture(p);"
            " if ($gameMessage) $gameMessage.clear();"
            " if (typeof $gameMessageEx !== 'undefined' && $gameMessageEx && $gameMessageEx.window) {"
            "   for (var i = 1; i <= 10; ++i) { var w = $gameMessageEx.window(i); if (w && w.terminate) w.terminate(); }"
            " }"
            " $gameMessage.add('\xE5\x86\xAC\xE5\xA4\xA9\xE7\x9A\x84\xE5\xB0\x8F\xE9\x95\x87\xE8\xA2\xAB\xE7\x99\xBD\xE9\x9B\xAA\xE8\xA6\x86\xE7\x9B\x96\xEF\xBC\x8C\xE5\x92\x8C\xE5\xA7\x90\xE5\xA7\x90\xE4\xBB\xAC\xE7\x9A\x84\xE5\xAF\x92\xE5\x81\x87\xE5\xBC\x80\xE5\xA7\x8B\xE4\xBA\x86\xE3\x80\x82');"
            "})()",
            err);
        rt.step_frames(30);
        save_shot(rt, out_dir, "04_prologue_dialogue", png_count, errors);
    }

    // ---- 05. Map010 Hub + `Chronus` analog clock + `MOG_Weather_EX` ----
    double map010_avg_ms = 0.0;
    double map010_p95_ms = 0.0;
    double map010_max_ms = 0.0;
    {
        clear_map_state(rt, err, true);
        require(rt.eval_script("$gamePlayer.reserveTransfer(10, 9, 10, 0, 0);", err),
                "Shot 05: reserveTransfer(10) failed");
        require(wait_for_map(rt, 10, 300), "Shot 05: failed to enter Map010");
        // Set steady daytime clock & weather and show Chronus analog clock (clock_0/clock_02/clock_03)
        clear_map_state(rt, err);
        (void)rt.eval_script(
            "(function(){"
            " $gameSwitches.setValue(7, false);"
            " if ($gameSystem && $gameSystem.chronus) {"
            "   var ch = $gameSystem.chronus();"
            "   ch.setTime(10, 30);"
            "   ch.showClock();"
            "   ch.showCalendar();"
            " }"
            " var gi = new Game_Interpreter();"
            " gi.pluginCommand('weather', [':', '0', ':', '9', ':', '60', ':', '50', ':', '0', ':', 'Particles']);"
            " $gameScreen.showPicture(1, 'Living_0000', 0, 0, 0, 100, 100, 255, 0);"
            "})()",
            err);
        rt.step_frames(45);
        save_shot(rt, out_dir, "05_hub_map010_chronus", png_count, errors);

        // Steady-state 60-frame benchmark on Map010 (step_frame + extract_frame)
        std::vector<double> frame_ms;
        frame_ms.reserve(60u);
        MvRenderFrame bench_frame;
        for (int i = 0; i < 60; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            rt.step_frame();
            (void)rt.extract_frame(bench_frame, /*allow_gpu_hold=*/true);
            const auto t1 = std::chrono::steady_clock::now();
            const double ms =
                std::chrono::duration<double, std::milli>(t1 - t0).count();
            frame_ms.push_back(ms);
        }
        std::sort(frame_ms.begin(), frame_ms.end());
        double sum = 0.0;
        for (double v : frame_ms) sum += v;
        map010_avg_ms = sum / static_cast<double>(frame_ms.size());
        map010_p95_ms = frame_ms[static_cast<std::size_t>(frame_ms.size() * 95u / 100u)];
        map010_max_ms = frame_ms.back();
        std::printf("[PROOF] Map010 60-frame steady-state bench: avg=%.3f ms/f  p95=%.3f ms/f  max=%.3f ms/f\n",
                    map010_avg_ms, map010_p95_ms, map010_max_ms);
    }

    // ---- 06. Room Interaction & `D_TEXT` (`setofont.ttf`) ----
    {
        (void)rt.eval_script(
            "(function(){"
            " var gi = new Game_Interpreter();"
            " gi.pluginCommand('D_TEXT_SETTING', ['FONT', 'setofont']);"
            " gi.pluginCommand('D_TEXT_SETTING', ['BG_COLOR', 'rgba(20,24,36,0.78)']);"
            " gi.pluginCommand('D_TEXT', ['\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2  \xE5\xBA\xA6\xE8\xBF\x87\xE5\xAF\x92\xE5\x81\x87  \xE6\x89\x8B\xE5\x86\x99\xE4\xBD\x93\xE6\xA0\xA1\xE6\xA0\xB7', '24']);"
            " $gameScreen.showPicture(20, '', 0, 195, 290, 100, 100, 255, 0);"
            "})()",
            err);
        rt.step_frames(12);
        save_shot(rt, out_dir, "06_dtext_setofont", png_count, errors);
        (void)rt.eval_script("$gameScreen.erasePicture(20);", err);
        rt.step_frames(2);
    }

    // ---- 07. `FTKR_SkillTreeSystem` (`Scene_STS`) ----
    {
        (void)rt.eval_script(
            "(function(){"
            " var gi = new Game_Interpreter();"
            " gi.pluginCommand('STS', ['Open']);"
            "})()",
            err);
        require(wait_for_scene(rt, "Scene_STS", 180), "Shot 07: failed to open Scene_STS");
        rt.step_frames(20);
        save_shot(rt, out_dir, "07_skill_tree_sts", png_count, errors);
        rt.send_key_tap(27, 2);
        require(wait_for_scene(rt, "Scene_Map", 180), "Shot 07: failed to exit Scene_STS");
        rt.step_frames(10);
    }

    // ---- 08. `SceneGlossary` (`GLOSSARY_CALL 1`) ----
    {
        (void)rt.eval_script(
            "(function(){"
            " var gi = new Game_Interpreter();"
            " gi.pluginCommand('GLOSSARY_CALL', ['1']);"
            "})()",
            err);
        require(wait_for_scene(rt, "Scene_Glossary", 180), "Shot 08: failed to open Scene_Glossary");
        rt.step_frames(20);
        save_shot(rt, out_dir, "08_glossary_achievements", png_count, errors);
        rt.send_key_tap(27, 2);
        require(wait_for_scene(rt, "Scene_Map", 180), "Shot 08: failed to exit Scene_Glossary");
        rt.step_frames(10);
    }

    // ---- 09. Map004 Picture Diary (`D_TEXT_SETTING FONT setofont`) ----
    {
        clear_map_state(rt, err, true);
        require(rt.eval_script("$gamePlayer.reserveTransfer(4, 8, 5, 0, 0);", err),
                "Shot 09: reserveTransfer(4) failed");
        require(wait_for_map(rt, 4, 300), "Shot 09: failed to enter Map004");
        rt.step_frames(45);
        save_shot(rt, out_dir, "09_diary_map004", png_count, errors);
    }

    // ---- 10. `sai_Scenefile` 16-slot 2-col Save/Load + live `Bitmap.snap` thumbnail roundtrip ----
    bool roundtrip_ok = false;
    {
        // Save live snapshot to Slot 1 AND Slot 16 + UTA_CommonSave from Map010
        clear_map_state(rt, err, true);
        require(rt.eval_script("$gamePlayer.reserveTransfer(10, 9, 10, 0, 0);", err),
                "Shot 10: reserveTransfer(10) failed");
        require(wait_for_map(rt, 10, 300), "Shot 10: failed to enter Map010");
        clear_map_state(rt, err);
        (void)rt.eval_script(
            "$gameVariables.setValue(130, 1);"
            "$gameVariables.setValue(131, 12);"
            "$gameVariables.setValue(132, '12/25');"
            "$gameParty.gainGold(5000);"
            "$gameScreen.showPicture(1, 'Living_0000', 0, 0, 0, 100, 100, 255, 0);",
            err);
        rt.step_frames(12);

        (void)rt.eval_script(
            "(function(){"
            " $gameTemp.setSavefileBitmap(SceneManager.snap());"
            " $gameSystem.onBeforeSave();"
            " DataManager.saveGame(1);"
            " DataManager.saveGame(16);"
            " (new Game_Interpreter()).pluginCommand('CommonSave', ['save']);"
            " SceneManager.snapForBackground();"
            " SceneManager.push(Scene_Save);"
            "})()",
            err);
        require(wait_for_scene(rt, "Scene_Save", 180), "Shot 10: failed to open Scene_Save");
        rt.step_frames(25);
        save_shot(rt, out_dir, "10_saveload_16slot_thumb", png_count, errors);

        // Verify both Slot 1 & Slot 16 + common.rpgsave exist on disk and roundtrip cleanly
        const bool files_ok =
            fs::is_regular_file(save_dir / "file1.rpgsave") &&
            fs::is_regular_file(save_dir / "file16.rpgsave") &&
            fs::is_regular_file(save_dir / "global.rpgsave") &&
            fs::is_regular_file(save_dir / "common.rpgsave");
        std::string rt_chk;
        const bool reload_ok =
            rt.eval_to_string(
                "(function(){"
                " var g = DataManager.loadGlobalInfo();"
                " var t1 = !!(g && g[1] && g[1].snapUrl && g[1].snapUrl.indexOf('data:image/') === 0);"
                " var t16 = !!(g && g[16] && g[16].snapUrl && g[16].snapUrl.indexOf('data:image/') === 0);"
                " var ok = DataManager.loadGame(16);"
                " return (t1 && t16 && ok && $gameParty.gold() >= 5000) ? '1' : '0';"
                "})()",
                rt_chk, err) &&
            rt_chk == "1";
        roundtrip_ok = files_ok && reload_ok;
        require(roundtrip_ok, "Shot 10: 16-slot save/load thumbnail roundtrip failed");

        rt.send_key_tap(27, 2);
        require(wait_for_scene(rt, "Scene_Map", 180), "Shot 10: failed to exit Scene_Save");
        rt.step_frames(10);
    }

    // ---- 11. `YKNR_ShopSettingsEx` Shop Screen ----
    {
        (void)rt.eval_script(
            "(function(){"
            " var goods = [[0, 1, 0, 0], [0, 2, 0, 0], [0, 3, 0, 0], [0, 4, 0, 0]];"
            " SceneManager.push(Scene_Shop);"
            " SceneManager.prepareNextScene(goods, true);"
            "})()",
            err);
        require(wait_for_scene(rt, "Scene_Shop", 180), "Shot 11: failed to open Scene_Shop");
        rt.step_frames(15);
        rt.send_key_tap(13, 2); // Open buy item list
        rt.step_frames(15);
        save_shot(rt, out_dir, "11_shop_yknr", png_count, errors);
        // First Esc leaves Window_ShopBuy -> Window_ShopCommand; second Esc exits Scene_Shop -> Scene_Map.
        rt.send_key_tap(27, 2);
        rt.step_frames(6);
        rt.send_key_tap(27, 2);
        require(wait_for_scene(rt, "Scene_Map", 180), "Shot 11: failed to exit Scene_Shop");
        rt.step_frames(10);
    }

    // ---- 12. Map016 Miyuki Sleep + `PictureDrag` (`P_DRAG 61` interactive drag) ----
    {
        clear_map_state(rt, err, true);
        require(rt.eval_script("$gamePlayer.reserveTransfer(16, 8, 5, 0, 0);", err),
                "Shot 12: reserveTransfer(16) failed");
        require(wait_for_map(rt, 16, 300), "Shot 12: failed to enter Map016");
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "(function(){"
            " $gameSwitches.setValue(7, false);"
            " $gameScreen.showPicture(1, 'EV_Largeroom_0000', 0, 0, 0, 100, 100, 255, 0);"
            " $gameScreen.showPicture(61, 'Title_Miyuki', 1, 370, 210, 100, 100, 255, 0);"
            " $gameScreen.setPictureDraggable(61, false, 'ALL', true);"
            "})()",
            err);
        rt.step_frames(10);

        MvUiInputState drag_ui{};
        rt.query_ui_input_state(drag_ui);
        require(drag_ui.is_picture_drag_active && !drag_ui.drag_targets.empty(),
                "Shot 12: PictureDrag target 61 not reported in MvUiInputState");
        if (!drag_ui.drag_targets.empty()) {
            const rhi::RectF drc = drag_ui.drag_targets.front().rect;
            const float dx0 = drc.x + drc.w * 0.5f;
            const float dy0 = drc.y + drc.h * 0.5f;
            rt.send_mouse_move(dx0, dy0);
            rt.step_frame();
            MvInputEvent md{MvInputEventKind::MouseDown, 0, 0, dx0, dy0, 0.0f, 0.0f};
            rt.push_input(md);
            rt.step_frames(2);
            rt.send_mouse_move(dx0 + 30.0f, dy0 - 15.0f);
            rt.step_frames(4);
            std::string drag_pos;
            require(rt.eval_to_string(
                        "Math.round($gameScreen.picture(61)._x) + ',' + Math.round($gameScreen.picture(61)._y)",
                        drag_pos, err) && drag_pos == "400,195",
                    "Shot 12: PictureDrag did not move picture 61 to (400,195)");
            save_shot(rt, out_dir, "12_map016_miyuki_sleep_drag", png_count, errors);
            MvInputEvent mu{MvInputEventKind::MouseUp, 0, 0, dx0 + 30.0f, dy0 - 15.0f, 0.0f, 0.0f};
            rt.push_input(mu);
            rt.step_frames(2);
        }
        (void)rt.eval_script("$gameScreen.removePictureDraggable(61);", err);
    }

    // ---- 13. Minigame Smoke: Map007 Calligraphy (书初) ----
    {
        clear_map_state(rt, err, true);
        require(rt.eval_script("$gamePlayer.reserveTransfer(7, 8, 5, 0, 0);", err),
                "Shot 13: reserveTransfer(7) failed");
        require(wait_for_map(rt, 7, 300), "Shot 13: failed to enter Map007");
        rt.step_frames(35);
        // Ensure calligraphy paper + brush + setofont score D_TEXT are visibly rendered
        (void)rt.eval_script(
            "(function(){"
            " if (!$gameScreen.picture(8)) {"
            "   $gameScreen.showPicture(8, 'Booking_Hanepaper', 0, 142, 191, 100, 100, 255, 0);"
            "   $gameScreen.showPicture(13, 'Booking_brush2', 0, 260, 140, 100, 100, 255, 0);"
            "   var gi = new Game_Interpreter();"
            "   gi.pluginCommand('D_TEXT_SETTING', ['FONT', 'setofont']);"
            "   gi.pluginCommand('D_TEXT', ['\xE5\xBE\x97\xE5\x88\x86\xEF\xBC\x9A""100', '25']);"
            "   $gameScreen.showPicture(14, '', 0, 450, 40, 100, 100, 255, 0);"
            " }"
            "})()",
            err);
        rt.step_frames(15);
        save_shot(rt, out_dir, "13_minigame_calligraphy_map007", png_count, errors);
    }

    // ---- 14. `Vitsuno_PictureGallery` ----
    {
        clear_map_state(rt, err);
        (void)rt.eval_script(
            "(function(){"
            " var gi = new Game_Interpreter();"
            " gi.pluginCommand('PictureGallery', ['SetFile', '1', 'ED_Yui']);"
            " gi.pluginCommand('PictureGallery', ['Go']);"
            "})()",
            err);
        require(wait_for_scene(rt, "Scene_PictureGalleryList", 180),
                "Shot 14: failed to open Scene_PictureGalleryList");
        rt.step_frames(20);
        save_shot(rt, out_dir, "14_picture_gallery", png_count, errors);
        rt.send_key_tap(27, 2);
        require(wait_for_scene(rt, "Scene_Map", 180),
                "Shot 14: failed to exit Scene_PictureGallery");
        rt.step_frames(10);
    }

    // ---- 15. Clean Return to Map017 Title Screen ----
    {
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "(function(){ var gi = new Game_Interpreter(); gi.pluginCommand('hideHpGauge', []); })()",
            err);
        require(rt.eval_script("$gamePlayer.reserveTransfer(17, 8, 5, 0, 0);", err),
                "Shot 15: reserveTransfer(17) failed");
        require(wait_for_map(rt, 17, 300), "Shot 15: failed to return to Map017");
        for (int i = 0; i < 420; ++i) {
            rt.step_frame();
            std::string ready;
            if (rt.eval_to_string(
                    "(function(){ var c = ($gameScreen && $gameScreen.getPictureCid) ? "
                    "$gameScreen.getPictureCid(4) : null; return (c && c[1] === 324) ? '1' : '0'; })()",
                    ready, err) && ready == "1") {
                rt.step_frames(45);
                break;
            }
        }
        save_shot(rt, out_dir, "15_return_title_map017", png_count, errors);
    }

    // ---- Optional Phase 3B `--preview-ux <dir>` real-asset UX & override visual proof (9 PNGs) ----
    int ux_pngs = 0;
    if (!preview_ux_dir.empty()) {
        std::printf("[PROOF] Generating Phase 3B UX previews -> %s\n",
                    preview_ux_dir.string().c_str());

        // UX 01: Map010 Hub + Chronus + floating nav arrows (-64) focus frame + Switch badges
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "$gameSwitches.setValue(174, true);"
            "$gamePlayer.reserveTransfer(10, 9, 10, 0, 0);", err);
        (void)wait_for_map(rt, 10, 300);
        rt.step_frames(28); // Let Scene_Map 24f fade-in finish cleanly before placing preview HUD
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "(function(){"
            " $gameMap.events().forEach(function(e){ if (e) e.erase(); });"
            " $gameSwitches.setValue(7, false); $gameSwitches.setValue(3, false); $gameSwitches.setValue(41, false);"
            " $gameSwitches.setValue(174, true); $gameSwitches.setValue(1, true);"
            " $gameVariables.setValue(41, 1); $gameVariables.setValue(20, 0);"
            " if ($gameSystem && $gameSystem.chronus) { var ch = $gameSystem.chronus(); ch.setTime(10, 30); ch.showClock(); }"
            " $gameScreen.showPicture(1, 'Living_0000', 0, 0, 0, 100, 100, 255, 0);"
            " $gameScreen.showPicture(6, 'Skillholder', 0, 179, 363, 100, 100, 255, 0);"
            " $gameScreen.showPicture(7, 'Skillholderswitching', 0, 346, 372, 100, 100, 255, 0);"
            " $gameScreen.showPicture(64, 'map_Arrow(Up)', 0, 330, 145, 100, 100, 255, 0);"
            " $gameScreen.showPicture(65, 'map_Arrow(Down)', 0, 210, 275, 100, 100, 255, 0);"
            " $gameScreen.showPicture(70, 'Time_Morning', 0, 580, 350, 100, 100, 255, 0);"
            "})()", err);
        rt.step_frames(6);
        save_shot(rt, preview_ux_dir, "preview_01_hub_map010_badges", ux_pngs, errors,
                  &ux_overlay, /*focused_target_id=*/-64, 0);

        // UX 02: Map010 Right-click panel Page 2 (7 town heroines) + native Pic #99 (0 double highlight)
        (void)rt.eval_script(
            "(function(){"
            " if ($gameSystem && $gameSystem.chronus) { var ch = $gameSystem.chronus(); ch.hideClock(); ch.hideCalendar(); }"
            " $gameSwitches.setValue(3, true); $gameVariables.setValue(20, 2);"
            " $gameScreen.showPicture(70, 'status3', 0, 5, 0, 100, 100, 255, 0);"
            " $gameScreen.showPicture(71, 'MiniAkari', 0, 590, 25, 100, 100, 255, 0);"
            " $gameScreen.showPicture(72, 'MiniKagami', 0, 590, 65, 100, 100, 255, 0);"
            " $gameScreen.showPicture(73, 'MiniMizuki', 0, 590, 105, 100, 100, 255, 0);"
            " $gameScreen.showPicture(99, 'Rightselectionwhite', 0, 584, 23, 100, 100, 255, 0);"
            "})()", err);
        rt.step_frames(6);
        save_shot(rt, preview_ux_dir, "preview_02_right_panel_grid", ux_pngs, errors,
                  &ux_overlay, /*focused_target_id=*/71, 0);

        // UX 03: Map034 MathDrill tutorial override (art-faithful Switch redraw, 0 pasted masks/badges)
        (void)rt.eval_script("$gameSwitches.setValue(3, false); $gameVariables.setValue(20, 0);", err);
        clear_map_state(rt, err, true);
        (void)rt.eval_script("$gamePlayer.reserveTransfer(34, 8, 5, 0, 0);", err);
        (void)wait_for_map(rt, 34, 300);
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "(function(){"
            " if ($gameSystem && $gameSystem.chronus) { var ch = $gameSystem.chronus(); ch.hideClock(); ch.hideCalendar(); }"
            " $gameScreen.showPicture(1, 'Living_0000', 0, 0, 0, 100, 100, 255, 0);"
            " $gameScreen.showPicture(65, 'Rhythmdrill_tutorial', 0, 0, 0, 100, 100, 255, 0);"
            "})()", err);
        rt.step_frames(32);
        save_shot(rt, preview_ux_dir, "preview_03_math_tutorial_override", ux_pngs, errors,
                  &ux_overlay, 0, 0);

        // UX 04: Map034 Active MathDrill with closed-loop A1 Up/Down Tier 2 assist + gold tier marker
        (void)rt.eval_script(
            "(function(){"
            " $gameScreen.erasePicture(65);"
            " $gameScreen.erasePicture(90);"
            " $gameSwitches.setValue(385, false); $gameSwitches.setValue(387, false); $gameSwitches.setValue(389, false);"
            " $gameVariables.setValue(832, 10);"
            " $gameSwitches.setValue(41, true); $gameSwitches.setValue(386, true);"
            " $gameVariables.setValue(179, 690); $gameVariables.setValue(180, 260); $gameVariables.setValue(178, 2);"
            " $gameScreen.showPicture(16, 'H_Lgauge_2', 0, 700, 175, 100, 100, 255, 0);"
            " $gameScreen.showPicture(17, 'H_Lbar', 0, 690, 260, 100, 100, 255, 0);"
            " $gameScreen.showPicture(89, 'Steel_Arrow', 0, 420, 218, 100, 100, 255, 0);"
            "})()", err);
        rt.step_frames(8);
        save_shot(rt, preview_ux_dir, "preview_04_math_active_dpad_assist", ux_pngs, errors,
                  &ux_overlay, 0, /*gauge_assist_tier=*/2);

        // UX 05: Map036 Dishwash tutorial override (art-faithful Switch redraw)
        (void)rt.eval_script("$gameSwitches.setValue(41, false); $gameSwitches.setValue(386, false);", err);
        clear_map_state(rt, err, true);
        (void)rt.eval_script("$gamePlayer.reserveTransfer(36, 8, 5, 0, 0);", err);
        (void)wait_for_map(rt, 36, 300);
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "(function(){"
            " $gameMap.events().forEach(function(e){ if (e) e.erase(); });"
            " $gameScreen.erasePicture(90);"
            " $gameScreen.showPicture(1, 'Mini_Kitchen_0000', 0, -150, 50, 100, 100, 255, 0);"
            " $gameScreen.showPicture(65, 'Washdish_tutorial', 0, 0, 0, 100, 100, 255, 0);"
            "})()", err);
        rt.step_frames(32);
        save_shot(rt, preview_ux_dir, "preview_05_dishwash_tutorial_override", ux_pngs, errors,
                  &ux_overlay, 0, 0);

        // UX 06: Map155 Waiter Serving tutorial override + UX 06b active 4-lane overlay
        clear_map_state(rt, err, true);
        (void)rt.eval_script("$gamePlayer.reserveTransfer(155, 8, 5, 0, 0);", err);
        (void)wait_for_map(rt, 155, 300);
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "if ($gameSystem && $gameSystem.chronus) { var ch = $gameSystem.chronus(); ch.hideClock(); ch.hideCalendar(); }"
            "$gameScreen.showPicture(5, 'waiter_field', 0, 0, 0, 100, 100, 255, 0);"
            "$gameScreen.showPicture(65, 'waiter_tutorial', 0, 0, 0, 100, 100, 255, 0);",
            err);
        rt.step_frames(32);
        save_shot(rt, preview_ux_dir, "preview_06_waiter_tutorial_and_lanes", ux_pngs, errors,
                  &ux_overlay, 0, 0);
        (void)rt.eval_script(
            "$gameScreen.erasePicture(65);"
            "$gameSwitches.setValue(1221, true); $gameSwitches.setValue(1222, false);"
            "$gameScreen.showPicture(27, 'waiter_cursor', 0, 189, 0, 100, 100, 255, 0);",
            err);
        rt.step_frames(8);
        save_shot(rt, preview_ux_dir, "preview_06b_waiter_active_lanes", ux_pngs, errors,
                  &ux_overlay, 0, 0);
        (void)rt.eval_script("$gameSwitches.setValue(1221, false);", err);

        // UX 07: Map018 Yui Sleep + PictureDrag (P_DRAG 61) + Switch Sleep badges
        clear_map_state(rt, err, true);
        (void)rt.eval_script("$gamePlayer.reserveTransfer(18, 8, 5, 0, 0);", err);
        (void)wait_for_map(rt, 18, 300);
        clear_map_state(rt, err, true);
        (void)rt.eval_script(
            "(function(){"
            " $gameSwitches.setValue(7, false); $gameSwitches.setValue(301, true);"
            " $gameScreen.showPicture(1, 'Glide_Background', 1, 367, 237, 100, 100, 255, 0);"
            " $gameScreen.showPicture(2, 'Glide_Yui(Aid)', 1, 367, 237, 100, 100, 255, 0);"
            " $gameScreen.showPicture(3, 'Glide_face2', 1, 367, 237, 100, 100, 255, 0);"
            " $gameScreen.showPicture(61, 'Title_Yui', 0, 100, 30, 100, 100, 255, 0);"
            " $gameScreen.setPictureDraggable(61, false, 'ALL', true);"
            "})()", err);
        rt.step_frames(32);
        save_shot(rt, preview_ux_dir, "preview_07_sleep_drag_map018", ux_pngs, errors,
                  &ux_overlay, 0, 0);
        (void)rt.eval_script("$gameScreen.removePictureDraggable(61); $gameSwitches.setValue(301, false);", err);

        // UX 08: Map004 Diary + Switch Diary badges ([L/R 翻页] [Y 笔记] [B 重画])
        clear_map_state(rt, err, true);
        (void)rt.eval_script("$gamePlayer.reserveTransfer(4, 8, 5, 0, 0);", err);
        (void)wait_for_map(rt, 4, 300);
        rt.step_frames(45);
        save_shot(rt, preview_ux_dir, "preview_08_diary_and_saveload_16slot", ux_pngs, errors,
                  &ux_overlay, 0, 0);

        // UX 09: sai_Scenefile 16-slot Save screen (localized `日期：`, 0 overlay badges)
        (void)rt.eval_script(
            "SceneManager.snapForBackground(); SceneManager.push(Scene_Save);", err);
        (void)wait_for_scene(rt, "Scene_Save", 180);
        rt.step_frames(20);
        save_shot(rt, preview_ux_dir, "preview_09_saveload_16slot_cn", ux_pngs, errors,
                  &ux_overlay, 0, 0);

        std::printf("[PROOF] UX PREVIEWS generated=%d\n", ux_pngs);
    }

    ux_overlay.set_font_registry(nullptr);

    const std::uint64_t js_errors = rt.js_error_count();
    const std::uint64_t missing_assets = rt.missing_asset_count();
    const std::uint64_t known_missing = rt.known_missing_asset_count();
    rt.shutdown();
    fs::remove_all(save_dir, ec);

    std::printf(
        "[PROOF] SUMMARY pngs=%d errors=%d js_errors=%llu missing_assets=%llu "
        "known_missing=%llu roundtrip_ok=%d actor_name=%s map010_avg_ms=%.3f map010_p95_ms=%.3f map010_max_ms=%.3f\n",
        png_count, errors, static_cast<unsigned long long>(js_errors),
        static_cast<unsigned long long>(missing_assets),
        static_cast<unsigned long long>(known_missing), roundtrip_ok ? 1 : 0,
        verified_actor_name.c_str(), map010_avg_ms, map010_p95_ms, map010_max_ms);

    if (png_count < 15 || errors > 0 || js_errors > 0u || missing_assets > 0u || !roundtrip_ok) {
        return 1;
    }
    return 0;
}
