// Phase 2 Module A + MV runtime unit & real-asset integration tests for Winter Memories.
#include "core/AtomicFile.hpp"
#include "mv/MvCanvas2D.hpp"
#include "mv/MvInputFormBridge.hpp"
#include "mv/MvPixiBridge.hpp"
#include "mv/MvRuntime.hpp"
#include "mv/MvSaveStore.hpp"
#include "mv/MvSceneExtractor.hpp"
#include "mv/MvSoftwareRenderer.hpp"
#include "mv/MvTilemap.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#define TEST_CHECK(expr)                                                                 \
    do {                                                                                 \
        if (!(expr)) {                                                                   \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

#define TEST_CHECK_MSG(expr, msg)                                                        \
    do {                                                                                 \
        if (!(expr)) {                                                                   \
            std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, #expr,   \
                         std::string(msg).c_str());                                      \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

namespace fs = std::filesystem;
using namespace winter;
using namespace winter::mv;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        std::random_device rd;
        path = fs::temp_directory_path() /
               ("winter_mv_rt_" + std::to_string(rd()) + "_" + std::to_string(rd()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_bytes(const fs::path& p, std::string_view s) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(s.data(), static_cast<std::streamsize>(s.size()));
    TEST_CHECK(f.good());
}

bool image_has_variance(const vfs::RgbaImage& img) {
    if (img.width <= 0 || img.height <= 0 || img.rgba.size() < 8u) return false;
    const std::uint8_t r0 = img.rgba[0], g0 = img.rgba[1], b0 = img.rgba[2];
    for (std::size_t i = 4u; i + 3u < img.rgba.size(); i += 4u) {
        if (img.rgba[i] != r0 || img.rgba[i + 1] != g0 || img.rgba[i + 2] != b0) return true;
    }
    return false;
}

void test_save_store() {
    // 1. Key-to-filename pure ASCII mapping across all 16 slots + global/config/common
    TEST_CHECK(MvSaveStore::key_to_filename("RPG Config") == "config.rpgsave");
    TEST_CHECK(MvSaveStore::key_to_filename("RPG Global") == "global.rpgsave");
    for (int slot = 1; slot <= 16; ++slot) {
        TEST_CHECK(MvSaveStore::key_to_filename("RPG File" + std::to_string(slot)) ==
                   ("file" + std::to_string(slot) + ".rpgsave"));
    }
    TEST_CHECK(MvSaveStore::key_to_filename("RPG Common") == "common.rpgsave");
    TEST_CHECK(MvSaveStore::key_to_filename("Achievement: Game") == "achievements.rpgsave");
    const std::string exotic = MvSaveStore::key_to_filename("../\xE5\x86\xAC\xE6\x97\xA5/bad");
    TEST_CHECK(exotic.rfind("kv_", 0) == 0 && exotic.find("..") == std::string::npos);
    for (unsigned char ch : exotic) TEST_CHECK(ch >= 0x20u && ch < 0x7Fu);

    // 2. save:// double-slash folding
    MvSaveStore sw_store("save:////");
    TEST_CHECK(sw_store.resolve_path("RPG File16") == "save:/file16.rpgsave");

    // 3. Atomic write, reload, .bak crash recovery, and remove
    TempDir tmp;
    MvSaveStore store((tmp.path / "save").string());
    std::string err, out;
    TEST_CHECK_MSG(store.save_item("RPG Config", "N4IgZg9g", err), err);
    TEST_CHECK_MSG(store.save_item("RPG Global", "GLOBAL_V1", err), err);
    TEST_CHECK_MSG(store.save_item("RPG File1", "FILE1_V1", err), err);
    TEST_CHECK_MSG(store.save_item("RPG File16", "FILE16_V1", err), err);
    TEST_CHECK_MSG(store.save_item("RPG Common", "COMMON_V1", err), err);
    TEST_CHECK(store.write_count() == 5u);
    TEST_CHECK(store.has_item("RPG File1"));
    TEST_CHECK(store.has_item("RPG File16"));
    TEST_CHECK(store.load_item("RPG File1", out) && out == "FILE1_V1");
    TEST_CHECK(store.load_item("RPG File16", out) && out == "FILE16_V1");
    TEST_CHECK(store.load_item("RPG Common", out) && out == "COMMON_V1");

    // Simulate power loss mid-overwrite: `.bak` holds FILE1_V1 while primary has NUL corruption -> auto-heal!
    TEST_CHECK_MSG(store.save_item("RPG File1", "FILE1_V2", err), err);
    const fs::path f1 = tmp.path / "save" / "file1.rpgsave";
    const fs::path f1_bak = tmp.path / "save" / "file1.rpgsave.bak";
    TEST_CHECK(fs::is_regular_file(f1) && !fs::exists(f1_bak));
    write_bytes(f1_bak, "FILE1_V1");
    {
        std::ofstream corrupt(f1, std::ios::binary | std::ios::trunc);
        const char zeros[16]{};
        corrupt.write(zeros, sizeof(zeros));
    }
    TEST_CHECK(store.load_item("RPG File1", out));
    TEST_CHECK(out == "FILE1_V1");
    TEST_CHECK(store.recovery_count() == 1u);

    // Missing primary with valid .bak -> has_item() fast metadata check sees .bak & load recovers!
    TEST_CHECK_MSG(store.save_item("RPG File2", "F2_A", err), err);
    const fs::path f2 = tmp.path / "save" / "file2.rpgsave";
    fs::rename(f2, tmp.path / "save" / "file2.rpgsave.bak");
    TEST_CHECK(store.has_item("RPG File2"));
    TEST_CHECK(store.load_item("RPG File2", out) && out == "F2_A");

    // 0-byte empty file must report has_item() == false (#68 P2-7)
    write_bytes(tmp.path / "save" / "file3.rpgsave", "");
    TEST_CHECK(!store.has_item("RPG File3"));
    TEST_CHECK(!store.has_item("RPG File15"));

    TEST_CHECK(store.remove_item("RPG File2"));
    TEST_CHECK(!store.has_item("RPG File2"));
    std::printf("[TEST] MvSaveStore 16-slot atomic write + .bak recovery + fast has_item OK\n");
}

void test_input_form_bridge() {
    const auto p = MvInputFormBridge::parse_args("x=270;y=170;n=1;max=4;btn_x=0;btn_y=30;init_n=1;");
    TEST_CHECK(p.x == 270 && p.y == 170 && p.actor_id == 1 && p.max_chars == 4u && p.init_actor_id == 1);

    const std::string def_name = "\xE5\xBC\x9F\xE5\xBC\x9F"; // "弟弟"
    PresetInputFormProvider prov(def_name);
    MvInputFormRequest req{};
    req.actor_id = 1;
    req.max_chars = 4u;
    req.initial_text = def_name;

    // Truncates > 4 CJK codepoints cleanly to 4 codepoints without splitting UTF-8
    prov.push_reply(true, "\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2"); // 冬日狂想曲 (5 chars)
    auto r1 = MvInputFormBridge::execute(&prov, req);
    TEST_CHECK(r1.submitted && r1.text == "\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3"); // 冬日狂想

    // Blank submission falls back to initial_text ("弟弟")
    prov.push_reply(true, "   \t\n ");
    auto r2 = MvInputFormBridge::execute(&prov, req);
    TEST_CHECK(r2.submitted && r2.text == def_name);

    // Cancel falls back to initial_text ("弟弟")
    prov.push_reply(false, "\xE5\x88\xAB\xE4\xBA\xBA");
    auto r3 = MvInputFormBridge::execute(&prov, req);
    TEST_CHECK(!r3.submitted && r3.text == def_name);

    // Null provider safely returns initial_text
    auto r4 = MvInputFormBridge::execute(nullptr, req);
    TEST_CHECK(r4.submitted && r4.text == def_name);
    TEST_CHECK(prov.prompt_count() == 3u);
    std::printf("[TEST] MvInputFormBridge parse/truncate/fallback OK\n");
}

void test_tilemap_emitter() {
    MvTilemap::Params p{};
    p.tile_width = 48;
    p.tile_height = 48;
    p.map_width = 4;
    p.map_height = 4;
    p.view_width = 192;
    p.view_height = 192;
    for (std::size_t i = 0; i < MvTilemap::kTilesetSlotCount; ++i) {
        p.tilesets[i] = MvTilemap::TilesetSlot{static_cast<SurfaceId>(i + 1u), 768, 768};
    }
    std::vector<int> data(6u * 4u * 4u, 0);
    auto set = [&](int x, int y, int z, int v) { data[(z * 4 + y) * 4 + x] = v; };
    set(0, 0, 0, MvTilemap::kTileIdA1);       // animated water A1 kind 0 shape 0 -> 4 quadrants
    set(1, 0, 0, MvTilemap::kTileIdA2 + 48);  // floor A2 kind 1
    set(1, 0, 1, MvTilemap::kTileIdA2 + 96);  // table tile above (1,1)
    set(2, 0, 0, MvTilemap::kTileIdA3);       // wall A3
    set(3, 0, 0, MvTilemap::kTileIdA5 + 5);   // normal A5 -> 1 quad
    set(0, 1, 2, 10);                         // B tile (marked higher 0x10)
    set(0, 1, 4, 0x05);                       // shadow bits (2 shadow quadrants)

    std::vector<int> flags(MvTilemap::kTileIdMax, 0);
    flags[10] = 0x10;                         // higher tile -> upper layer
    flags[MvTilemap::kTileIdA2 + 96] = 0x80;  // table tile -> triggers table edge on (1,1)

    p.map_data = data;
    p.flags = flags;

    std::vector<MvDrawCmd> lower0, lower1, upper;
    p.animation_frame = 0;
    MvTilemap::emit_layer(p, false, lower0);
    p.animation_frame = 1;
    MvTilemap::emit_layer(p, false, lower1);
    MvTilemap::emit_layer(p, true, upper);

    TEST_CHECK(!lower0.empty());
    TEST_CHECK(upper.size() == 1u);
    TEST_CHECK(upper[0].surface == 6u);
    for (const auto& cmd : lower0) {
        TEST_CHECK(cmd.sampler == MvSamplerMode::Nearest);
        if (!cmd.is_solid) {
            TEST_CHECK(cmd.uv_clamp[0] == 0.0f && cmd.uv_clamp[1] == 0.0f &&
                       cmd.uv_clamp[2] == 1.0f && cmd.uv_clamp[3] == 1.0f);
        }
    }
    for (const auto& cmd : upper) {
        TEST_CHECK(cmd.sampler == MvSamplerMode::Nearest);
        if (!cmd.is_solid) {
            TEST_CHECK(cmd.uv_clamp[0] == 0.0f && cmd.uv_clamp[1] == 0.0f &&
                       cmd.uv_clamp[2] == 1.0f && cmd.uv_clamp[3] == 1.0f);
        }
    }
    TEST_CHECK(std::fabs(lower0[0].uv_xy[0] - lower1[0].uv_xy[0]) > 1e-4f);
    const bool has_shadow = std::any_of(lower0.begin(), lower0.end(),
                                        [](const MvDrawCmd& c) { return c.is_solid && c.color.a > 0; });
    TEST_CHECK(has_shadow);
    std::printf("[TEST] MvTilemap autotile/animation/shadow/Nearest OK\n");
}

void test_pixi_bridge_and_extractor_unit() {
    TempDir tmp;
    write_bytes(tmp.path / "data" / "System.json", R"({"gameTitle":"unit"})");
    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK_MSG(vfs.mount(tmp.path.string(), err), err);

    MvSaveStore save((tmp.path / "save").string());
    HeadlessAudioSink audio;
    PresetInputFormProvider inp("OK");
    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;
    cfg.audio = &audio;
    cfg.save = &save;
    cfg.input_form = &inp;

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    // Test Canvas2D, getAlphaPixel, PIXI Sprite/TilingSprite/WindowLayer/ToneFilter extraction,
    // dual sampler policy, MakeScreenMovie Safe No-Op, F2..F10 drop + KeyCode 84 ('T') passthrough,
    // PictureZIndex sort order, and String.prototype.replace RegExp.$1..$9.
    const char* script = R"JS(
      var stage = new PIXI.Container();
      // 1. Character sprite -> Nearest
      var cChar = document.createElement('canvas');
      cChar.id = 'GameCanvas';
      document.body.appendChild(cChar);
      cChar.width = 32; cChar.height = 32;
      var ctxC = cChar.getContext('2d');
      ctxC.fillStyle = '#ff0000';
      ctxC.fillRect(0, 0, 16, 16);
      var spChar = new PIXI.Sprite(PIXI.Texture.fromCanvas(cChar, PIXI.SCALE_MODES.NEAREST));
      spChar._character = {};
      spChar.x = 10; spChar.y = 20;
      stage.addChild(spChar);

      // 2. Picture sprite with tone -> Linear + MvToneParams
      var cPic = document.createElement('canvas');
      cPic.width = 40; cPic.height = 30;
      var ctxP = cPic.getContext('2d');
      ctxP.fillStyle = 'rgba(0, 128, 255, 1)';
      ctxP.fillRect(0, 0, 40, 30);
      var spPic = new PIXI.Sprite(PIXI.Texture.fromCanvas(cPic, PIXI.SCALE_MODES.LINEAR));
      spPic._pictureId = 5;
      spPic._colorTone = [51, 0, -51, 128];
      spPic._blendColor = [255, 255, 255, 64];
      spPic.x = 100; spPic.y = 50;
      stage.addChild(spPic);

      // 3. TilingSprite (MOG_Weather_EX / BMSP_MapFog) -> uv_repeat + Add blend + Linear
      var ts = new PIXI.extras.TilingSprite(PIXI.Texture.fromCanvas(cPic), 200, 100);
      ts.tilePosition.set(-12, -8);
      ts.blendMode = PIXI.BLEND_MODES.ADD;
      stage.addChild(ts);

      // 4. Container with non-identity ColorMatrixFilter -> PushLayer + PopLayer(Tone)
      var filtBox = new PIXI.Container();
      var cmf = new PIXI.filters.ColorMatrixFilter();
      cmf.saturate(-1, false);
      filtBox.filters = [cmf];
      var g = new PIXI.Graphics();
      g.beginFill(0x224466, 0.8); g.drawRect(0, 0, 50, 50); g.endFill();
      filtBox.addChild(g);
      stage.addChild(filtBox);

      // 5. WindowLayer with 2 overlapping windows -> PushLayer + 2x ClearRect + PopLayer
      var wl = new PIXI.Container();
      wl._winterKind = 'WindowLayer';
      wl._width = 745; wl._height = 400;
      var w1 = new PIXI.Container(); w1._isWindow = true; w1.openness = 255; w1.x = 10; w1.y = 10; w1.width = 200; w1.height = 100;
      var w2 = new PIXI.Container(); w2._isWindow = true; w2.openness = 128; w2.x = 50; w2.y = 30; w2.width = 180; w2.height = 80;
      wl.addChild(w1); wl.addChild(w2);
      stage.addChild(wl);

      // 6. MakeScreenMovie Safe No-Op checks
      var recOk = (MediaRecorder.isTypeSupported('video/webm') === false) &&
                  (cChar.captureStream() instanceof MediaStream) &&
                  (document.querySelector('#GameCanvas') === cChar);

      // 7. RegExp.$1..$9 on String.prototype.replace
      'abc-123-xyz'.replace(/([a-z]+)-(\d+)/, function() { return 'ok'; });
      var reOk = (RegExp.$1 === 'abc' && RegExp.$2 === '123');

      globalThis.__pcKeyHit = 0;
      document.addEventListener('keydown', function(e) { globalThis.__pcKeyHit += e.keyCode; });
      globalThis.__stage = stage;
      __winter.canvasGetAlphaPixel(cChar._surf, 5, 5) + ':' +
      __winter.canvasGetAlphaPixel(cChar._surf, 25, 25) + ':' +
      (recOk ? '1' : '0') + ':' + (reOk ? '1' : '0');
    )JS";
    std::string out;
    TEST_CHECK_MSG(bridge.eval_to_string(script, out, err), err);
    TEST_CHECK_MSG(out == "255:0:1:1", out);

    // F2..F10 (113..121, including MakeScreenMovie F10) must be dropped; Enter (13) & 'T' (84) must pass.
    for (int kc : {113, 114, 115, 116, 117, 118, 119, 120, 121}) {
        MvInputEvent ev{};
        ev.kind = MvInputEventKind::KeyDown;
        ev.key_code = kc;
        bridge.dispatch_input(ev);
    }
    TEST_CHECK(bridge.eval_to_string("String(globalThis.__pcKeyHit)", out, err) && out == "0");
    {
        MvInputEvent ev{};
        ev.kind = MvInputEventKind::KeyDown;
        ev.key_code = 13;
        bridge.dispatch_input(ev);
    }
    {
        MvInputEvent ev{};
        ev.kind = MvInputEventKind::KeyDown;
        ev.key_code = 84; // 'T' -> 'tasukete'
        bridge.dispatch_input(ev);
    }
    TEST_CHECK(bridge.eval_to_string("String(globalThis.__pcKeyHit)", out, err) && out == "97");

    // Extract & software-render the synthetic stage
    JSContext* ctx = bridge.context();
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue stage = JS_GetPropertyStr(ctx, global, "__stage");
    MvRenderFrame frame;
    TEST_CHECK(MvSceneExtractor::extract(bridge, stage, kMvLogicalW, kMvLogicalH, frame));
    JS_FreeValue(ctx, stage);
    JS_FreeValue(ctx, global);

    int nearest_cnt = 0, linear_cnt = 0, repeat_cnt = 0, clear_cnt = 0, tone_pop_cnt = 0, sprite_tone_cnt = 0;
    for (const auto& cmd : frame.commands) {
        if (cmd.kind == MvDrawCmdKind::Quad && !cmd.is_solid) {
            if (cmd.sampler == MvSamplerMode::Nearest) ++nearest_cnt;
            if (cmd.sampler == MvSamplerMode::Linear) ++linear_cnt;
            if (cmd.uv_repeat) ++repeat_cnt;
            if (!cmd.tone.is_identity()) ++sprite_tone_cnt;
        } else if (cmd.kind == MvDrawCmdKind::ClearRect) {
            ++clear_cnt;
        } else if (cmd.kind == MvDrawCmdKind::PopLayer && cmd.shader == MvShaderKind::Tone) {
            ++tone_pop_cnt;
        }
    }
    TEST_CHECK(nearest_cnt == 1);
    TEST_CHECK(linear_cnt == 2); // spPic + TilingSprite
    TEST_CHECK(repeat_cnt == 1);
    TEST_CHECK(sprite_tone_cnt == 1);
    TEST_CHECK(clear_cnt == 2);
    TEST_CHECK(tone_pop_cnt == 1);

    vfs::RgbaImage img;
    TEST_CHECK_MSG(MvSoftwareRenderer::render(frame, img, err), err);
    TEST_CHECK(img.width == kMvLogicalW && img.height == kMvLogicalH && image_has_variance(img));
    TEST_CHECK(bridge.js_error_count() == 0u);
    bridge.shutdown();
    TEST_CHECK(bridge.live_surface_count() == 0u);
    std::printf("[TEST] MvPixiBridge + MvSceneExtractor + MvSoftwareRenderer unit OK\n");
}

fs::path find_sample_dir() {
    if (const char* env = std::getenv("WINTER_SAMPLE_DIR")) {
        if (*env) return fs::path(env);
    }
    return fs::path(WINTER_SOURCE_DIR) / "\xE6\xA0\xB7\xE6\x9C\xAC" / "clean_v104";
}

void test_real_game_boot_and_features() {
    const fs::path sample = find_sample_dir();
    std::error_code ec;
    if (!fs::is_regular_file(sample / "data" / "System.json", ec)) {
        std::printf("[TEST] real-asset MV boot SKIPPED (no sample at %s)\n", sample.string().c_str());
        return;
    }

    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK_MSG(vfs.mount(sample.string(), err), err);
    (void)vfs.preload_data_files();

    TempDir save_tmp;
    MvSaveStore save((save_tmp.path / "save").string());
    const std::string def_name = "\xE5\xBC\x9F\xE5\xBC\x9F"; // "弟弟"
    PresetInputFormProvider inp(def_name);

    HeadlessAudioSink audio;
    MvRuntimeConfig cfg{};
    cfg.vfs = &vfs;
    cfg.audio = &audio;
    cfg.save = &save;
    cfg.input_form = &inp;

    MvRuntime rt;
    TEST_CHECK_MSG(rt.init(cfg, err), err);

    // 8 core scripts + main.js + 59 enabled plugins = 68 scripts!
    std::printf("[TEST] loaded scripts: %zu, js_errors: %llu\n",
                rt.loaded_script_count(), static_cast<unsigned long long>(rt.js_error_count()));
    TEST_CHECK_MSG(rt.js_error_count() == 0u, rt.last_error());
    TEST_CHECK(rt.loaded_script_count() == 68u);

    // Verify zero-duplication standard font chain (5 unique font files + aliases)
    TEST_CHECK(rt.font_registry() != nullptr);
    TEST_CHECK(rt.font_registry()->loaded_face_count() == 5u);
    TEST_CHECK(rt.font_registry()->has_font("GameFont"));
    TEST_CHECK(rt.font_registry()->has_font("LOLITA"));
    TEST_CHECK(rt.font_registry()->has_font("setofont"));
    TEST_CHECK(rt.font_registry()->has_font("cour"));
    TEST_CHECK(rt.font_registry()->has_font("azuki"));
    TEST_CHECK(rt.font_registry()->has_font("kaku"));

    // 1. Verify authentic 1:1 boot flow (Yami_SkipTitle overrides Scene_Boot.start -> Map017 Title)
    //    AND verify MadeWithMv splash asset (`img/system/MadeWithMv`) was preloaded by Scene_Boot.
    bool title_ready = false;
    for (int i = 0; i < 600; ++i) {
        rt.step_frame();
        std::string ready;
        if (rt.current_map_id() == 17 &&
            rt.eval_to_string(
                "(function(){ var c = ($gameScreen && $gameScreen.getPictureCid) ? "
                "$gameScreen.getPictureCid(4) : null; return (c && c[1] === 324) ? '1' : '0'; })()",
                ready, err) && ready == "1") {
            rt.step_frames(35);
            title_ready = true;
            break;
        }
    }
    TEST_CHECK_MSG(title_ready, "Failed to reach Map017 title screen with Pic #4 CE324");
    {
        std::string mv_logo_ok;
        TEST_CHECK(rt.eval_to_string(
            "(typeof Scene_Splash === 'function' && __winter.vfsImageExists('img/system/MadeWithMv.png')) ? '1' : '0'",
            mv_logo_ok, err));
        TEST_CHECK_MSG(mv_logo_ok == "1", "MadeWithMv plugin / asset check failed");
    }
    TEST_CHECK_MSG(rt.js_error_count() == 0u, rt.last_error());
    TEST_CHECK_MSG(rt.missing_asset_count() == 0u, "unexpected missing assets on title");
    TEST_CHECK(rt.current_scene_name() == "Scene_Map");
    TEST_CHECK(rt.current_map_id() == 17);
    TEST_CHECK(rt.actor_name(1) == def_name);

    // 3. Check 745x400, ImageCache.limit, maxSavefiles=16, sai_Scenefile localized label,
    //    Input.keyMapper[84]='tasukete', MakeScreenMovie Safe No-Op, MOG_Weather_EX on Map017
    std::string probe;
    TEST_CHECK(rt.eval_to_string(
        "Graphics.width + 'x' + Graphics.height + '|' + ImageCache.limit + '|' + "
        "DataManager.maxSavefiles() + '|' + Input.keyMapper[84] + '|' + "
        "(SceneManager.isScreenRecording() ? '1' : '0') + '|' + "
        "PluginManager.parameters('sai_Scenefile')['hizuke TEXT']",
        probe, err));
    TEST_CHECK_MSG(probe == "745x400|240000000|16|tasukete|0|\xE6\x97\xA5\xE6\x9C\x9F\xEF\xBC\x9A", probe);

    // 4. Verify MousePointerExtend Winter switches (78->4, 10->2, 11->3, 25->4, 8->5, default->1)
    TEST_CHECK(rt.active_cursor_index() == 1);
    TEST_CHECK(rt.eval_script("$gameSwitches.setValue(10, true);", err));
    TEST_CHECK(rt.active_cursor_index() == 2);
    TEST_CHECK(rt.eval_script("$gameSwitches.setValue(10, false); $gameSwitches.setValue(11, true);", err));
    TEST_CHECK(rt.active_cursor_index() == 3);
    TEST_CHECK(rt.eval_script("$gameSwitches.setValue(11, false); $gameSwitches.setValue(78, true);", err));
    TEST_CHECK(rt.active_cursor_index() == 4);
    TEST_CHECK(rt.eval_script("$gameSwitches.setValue(78, false); $gameSwitches.setValue(8, true);", err));
    TEST_CHECK(rt.active_cursor_index() == 5);
    TEST_CHECK(rt.eval_script("$gameSwitches.setValue(8, false);", err));
    TEST_CHECK(rt.active_cursor_index() == 1);

    // 5. Render Map017 title & check closed direct windows + zero-copy GPU hold
    MvRenderFrame frame;
    TEST_CHECK(rt.extract_frame(frame));
    TEST_CHECK(!frame.commands.empty());
    vfs::RgbaImage title_img;
    TEST_CHECK_MSG(MvSoftwareRenderer::render(frame, title_img, err), err);
    TEST_CHECK(title_img.width == 745 && title_img.height == 400 && image_has_variance(title_img));

    {
        MvRenderFrame gpu_f;
        TEST_CHECK(rt.extract_frame(gpu_f, /*allow_gpu_hold=*/true));
        TEST_CHECK(!gpu_f.hold_previous_frame && !gpu_f.commands.empty());

        TEST_CHECK_MSG(rt.eval_script("SceneManager._sceneStarted = false;", err), err);
        MvRenderFrame hold_f;
        TEST_CHECK(rt.extract_frame(hold_f, /*allow_gpu_hold=*/true));
        TEST_CHECK(hold_f.hold_previous_frame && hold_f.commands.empty());
        TEST_CHECK_MSG(rt.eval_script("SceneManager._sceneStarted = true;", err), err);
    }

    // 6. WebAudio GC finalizer & active-listener root hygiene
    {
        const std::size_t live_before = audio.live_voice_count();
        TEST_CHECK_MSG(rt.eval_script(
            "(function(){"
            " for (var i = 0; i < 16; ++i) {"
            "   var w = new WebAudio('audio/se/Cursor1.ogg');"
            "   w.play(false, 0);"
            "   w.stop();"
            " }"
            "})()", err), err);
        TEST_CHECK(rt.bridge().pinned_audio_listener_count() <= live_before);
        JS_RunGC(rt.bridge().runtime());
        TEST_CHECK(audio.live_voice_count() <= live_before + 1u);
    }

    // 7. Nupu_AnimeSetter: bounded _NP_ImageCacheArr (<= 512) + raw nested UTF-8 path decode!
    {
        TEST_CHECK_MSG(rt.eval_script(
            "(function(){"
            " var gi = new Game_Interpreter();"
            " for (var i = 0; i < 620; ++i) gi.SetPict(95, 'pictures/22/E_\xE7\xBB\x93\xE8\xA1\xA3_Horizon1', 0, 0, 255, 100, 100, 0);"
            " $gameScreen.erasePicture(95);"
            "})()", err), err);
        rt.step_frames(2);
        std::string nplen;
        TEST_CHECK(rt.eval_to_string("String(_NP_ImageCacheArr.length)", nplen, err));
        TEST_CHECK_MSG(std::atoi(nplen.c_str()) <= 512, "Nupu cache leaked: " + nplen);
        TEST_CHECK_MSG(rt.js_error_count() == 0u, rt.last_error());
        TEST_CHECK_MSG(rt.missing_asset_count() == 0u, "Nupu nested UTF-8 path failed to resolve");
    }

    // 8. PictureDrag real end-to-end test: P_DRAG 61 on a picture WITHOUT PictureCallCommon commandIds!
    {
        TEST_CHECK_MSG(rt.eval_script(
            "(function(){"
            " $gameScreen.showPicture(61, 'Title_Beginning', 1, 350, 200, 100, 100, 255, 0);"
            " $gameScreen.setPictureDraggable(61, false, 'ALL', true);"
            "})()", err), err);
        rt.step_frames(4);

        MvUiInputState ui{};
        rt.query_ui_input_state(ui);
        TEST_CHECK_MSG(ui.is_picture_drag_active, "Expected PictureDrag active in MvUiInputState");
        bool found61 = false;
        rhi::RectF rc61{};
        for (const auto& dt : ui.drag_targets) {
            if (dt.picture_id == 61) {
                found61 = true;
                rc61 = dt.rect;
                TEST_CHECK(dt.allow_x && dt.allow_y && !dt.is_dragging);
            }
        }
        TEST_CHECK_MSG(found61, "Expected picture 61 in drag_targets");

        // Perform real drag press -> move (+40, +25) -> release
        const float sx = rc61.x + rc61.w * 0.5f;
        const float sy = rc61.y + rc61.h * 0.5f;
        rt.send_mouse_move(sx, sy);
        rt.step_frame();
        MvInputEvent md{};
        md.kind = MvInputEventKind::MouseDown;
        md.button = 0;
        md.x = sx;
        md.y = sy;
        rt.push_input(md);
        rt.step_frames(2);

        rt.query_ui_input_state(ui);
        bool dragging_now = false;
        for (const auto& dt : ui.drag_targets) {
            if (dt.picture_id == 61 && dt.is_dragging) dragging_now = true;
        }
        TEST_CHECK_MSG(dragging_now, "PictureDrag failed to enter _isDragging on press!");

        rt.send_mouse_move(sx + 40.0f, sy + 25.0f);
        rt.step_frames(2);

        MvInputEvent mu{};
        mu.kind = MvInputEventKind::MouseUp;
        mu.button = 0;
        mu.x = sx + 40.0f;
        mu.y = sy + 25.0f;
        rt.push_input(mu);
        rt.step_frames(2);

        std::string pos_str;
        TEST_CHECK(rt.eval_to_string(
            "Math.round($gameScreen.picture(61)._x) + ',' + Math.round($gameScreen.picture(61)._y)",
            pos_str, err));
        TEST_CHECK_MSG(pos_str == "390,225", "PictureDrag expected move to 390,225, got " + pos_str);

        // Also verify SceneManager._scene.forceReleasePicture() does not throw ReferenceError
        TEST_CHECK_MSG(rt.eval_script("SceneManager._scene.forceReleasePicture();", err), err);
        TEST_CHECK_MSG(rt.eval_script("$gameScreen.removePictureDraggable(61); $gameScreen.erasePicture(61);", err), err);
        rt.step_frames(2);
        std::printf("[TEST] PictureDrag press->move->release + MvUiInputState OK\n");
    }

    // 9. Click Map017 Title_Beginning (#4) -> Map021 Opening + 111_InputForm custom name ("冬人")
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
        const std::string custom_name = "\xE5\x86\xAC\xE4\xBA\xBA"; // "冬人"
        inp.push_reply(true, custom_name);
        // Hover 6 frames so CE#325 (`this.wait(1)`) completes before click fires CE#324.
        rt.send_mouse_click(start_rc.x + start_rc.w * 0.5f, start_rc.y + start_rc.h * 0.5f, 0, 6);

        // CE#324 fades 240f -> Map022 (OP_Attention + 1 text box) -> tap Enter -> Map021!
        for (int i = 0; i < 600 && rt.current_map_id() != 22 && rt.current_map_id() != 21; ++i) {
            rt.step_frame();
        }
        TEST_CHECK_MSG(rt.current_map_id() == 22 || rt.current_map_id() == 21,
                       "Failed to transfer from Map017 to Map022/Map021");
        // Map022 EV2: Wait 60f + fade-in 180f + ShowText (OP_Attention) + fade-out 180f = ~430f
        for (int i = 0; i < 700 && rt.current_map_id() != 21; ++i) {
            if (i % 15 == 10) rt.send_key_tap(13, 2);
            else rt.step_frame();
        }
        TEST_CHECK_MSG(rt.current_map_id() == 21, "Failed to transfer from Map022 to Map021");

        for (int i = 0; i < 400 && inp.prompt_count() < 1u; ++i) {
            if (i % 12 == 0) rt.send_key_tap(13, 2);
            else rt.step_frame();
        }
        TEST_CHECK_MSG(inp.prompt_count() >= 1u, "111_InputForm never triggered on Map021");
        TEST_CHECK_MSG(rt.actor_name(1) == custom_name, "Expected actor 1 renamed to 冬人");

        // Render Map021 (contains >2048px OP_Mountain!)
        MvRenderFrame m21_f;
        TEST_CHECK(rt.extract_frame(m21_f));
        vfs::RgbaImage m21_img;
        TEST_CHECK_MSG(MvSoftwareRenderer::render(m21_f, m21_img, err), err);
        TEST_CHECK(image_has_variance(m21_img));
        std::printf("[TEST] Map021 opening + 111_InputForm rename (%s) OK\n", custom_name.c_str());

        // 10. Map016 (Miyuki sleep map) clean load & PictureZIndex test
        //     Clear Map021's autorun + FTKR_ExMessageWindow2 windows so reserveTransfer executes cleanly.
        TEST_CHECK_MSG(rt.eval_script(
            "(function(){"
            " $gameMap.events().forEach(function(e){ if (e && e.page() && e.page().trigger === 3) e.erase(); });"
            " $gameMap._interpreter.clear();"
            " $gameMessage.clear();"
            " if (typeof $gameMessageEx !== 'undefined' && $gameMessageEx && $gameMessageEx.window) {"
            "   for (var i = 1; i <= 10; ++i) { var w = $gameMessageEx.window(i); if (w && w.terminate) w.terminate(); }"
            " }"
            " $gamePlayer.reserveTransfer(16, 8, 5, 0, 0);"
            "})()", err), err);
        for (int i = 0; i < 240 && rt.current_map_id() != 16; ++i) rt.step_frame();
        TEST_CHECK_MSG(rt.current_map_id() == 16, "Failed to transfer to Map016");
        rt.step_frames(15);
        TEST_CHECK_MSG(rt.js_error_count() == 0u, rt.last_error());

        // 11. Real 16-slot sai_Scenefile save/load + live Bitmap.snap thumbnail + UTA_CommonSave roundtrip
        TEST_CHECK_MSG(rt.eval_script(
            "(function(){"
            " $gameTemp.setSavefileBitmap(SceneManager.snap());"
            " $gameSystem.onBeforeSave();"
            " var ok1 = DataManager.saveGame(1);"
            " var ok16 = DataManager.saveGame(16);"
            " (new Game_Interpreter()).pluginCommand('CommonSave', ['save']);"
            " if (!ok1 || !ok16) throw new Error('saveGame failed');"
            "})()", err), err);
        rt.step_frames(2);
        TEST_CHECK(fs::is_regular_file(save_tmp.path / "save" / "file1.rpgsave"));
        TEST_CHECK(fs::is_regular_file(save_tmp.path / "save" / "file16.rpgsave"));
        TEST_CHECK(fs::is_regular_file(save_tmp.path / "save" / "global.rpgsave"));
        TEST_CHECK(fs::is_regular_file(save_tmp.path / "save" / "common.rpgsave"));

        // Fresh MvRuntime loads Slot 16 and verifies actor name & live thumbnail data URL!
        rt.shutdown();
        MvRuntime rt2;
        TEST_CHECK_MSG(rt2.init(cfg, err), err);
        for (int i = 0; i < 120; ++i) {
            rt2.step_frame();
            std::string ok_boot;
            if (rt2.eval_to_string("($dataSystem && $dataActors) ? '1' : '0'", ok_boot, err) &&
                ok_boot == "1") {
                break;
            }
        }
        std::string load_chk;
        TEST_CHECK_MSG(rt2.eval_to_string(
            "(function(){"
            " var g = DataManager.loadGlobalInfo();"
            " var thumbOk = !!(g && g[16] && typeof g[16].snapUrl === 'string' && g[16].snapUrl.indexOf('data:image/') === 0);"
            " var loaded = DataManager.loadGame(16);"
            " return (thumbOk ? '1' : '0') + ':' + (loaded ? '1' : '0') + ':' + $gameActors.actor(1).name();"
            "})()", load_chk, err), err);
        TEST_CHECK_MSG(load_chk == ("1:1:" + custom_name), "Save roundtrip mismatch: " + load_chk);
        TEST_CHECK_MSG(rt2.js_error_count() == 0u, rt2.last_error());
        TEST_CHECK_MSG(rt2.missing_asset_count() == 0u, "Unexpected missing assets on reload");

        // 12. Phase 3B read-only telemetry: 4 broken skill icon aliases (0 missing assets),
        //     Map010 floating nav arrows Pic #64..67 (-64..-67), and MvGameplayMode classification.
        TEST_CHECK_MSG(rt2.eval_script(
            "(function(){"
            " $gamePlayer.reserveTransfer(10, 9, 10, 0, 0);"
            " if (!(SceneManager._scene instanceof Scene_Map)) SceneManager.goto(Scene_Map);"
            "})()", err), err);
        for (int i = 0; i < 300 && (rt2.current_scene_name() != "Scene_Map" || rt2.current_map_id() != 10); ++i) {
            rt2.step_frame();
        }
        TEST_CHECK_MSG(rt2.current_map_id() == 10, "Failed to transfer to Map010 in rt2");
        TEST_CHECK_MSG(rt2.eval_script(
            "(function(){"
            " $gameMap.events().forEach(function(e){ if (e && e.page() && e.page().trigger === 3) e.erase(); });"
            " $gameMap._interpreter.clear();"
            " $gameSwitches.setValue(7, false);"
            " $gameSwitches.setValue(174, true);"
            " $gameSwitches.setValue(41, false);"
            " $gameVariables.setValue(41, 1);"
            " $gameScreen.showPicture(64, 'map_Arrow(Up)', 0, 300, 120, 100, 100, 255, 0);"
            " $gameScreen.showPicture(65, 'map_Arrow(Down)', 0, 220, 260, 100, 100, 255, 0);"
            " $gameScreen.showPicture(20, 'Skill_(\xE6\xB7\xAB\xE4\xB9\xB1)\xE8\x86\xA3\xE5\x86\x85\xE6\x94\xBE\xE5\xB0\xBF', 0, 10, 10, 100, 100, 255, 0);"
            " $gameScreen.showPicture(21, 'Skill_(\xE5\xA5\x89\xE4\xBB\x95)\xE5\xB0\xBB\xE3\x82\xB3\xE3\x82\xAD', 0, 50, 10, 100, 100, 255, 0);"
            " $gameScreen.showPicture(22, 'Skill_(\xE5\xA5\x89\xE4\xBB\x95)\xE3\x83\x8F\xE3\x83\xBC\xE3\x83\x89\xE3\x83\x95\xE3\x82\xA7\xE3\x83\xA9', 0, 90, 10, 100, 100, 255, 0);"
            " $gameScreen.showPicture(23, 'Skill_(\xE5\xA4\x89\xE6\x85\x8B)\xE3\x83\x88\xE3\x82\xA4\xE3\x83\xAC\xE6\xB1\x8E\xE7\x94\xA8', 0, 130, 10, 100, 100, 255, 0);"
            "})()", err), err);
        rt2.step_frames(10);

        MvUiInputState ui10{};
        rt2.query_ui_input_state(ui10);
        TEST_CHECK(!ui10.is_loading_transition);
        TEST_CHECK(ui10.gameplay_mode == MvGameplayMode::NormalHub);
        TEST_CHECK(ui10.hub_location_id == 1);
        TEST_CHECK(ui10.can_tasukete);
        bool found_arrow_64 = false;
        bool found_arrow_65 = false;
        for (const auto& t : ui10.targets) {
            if (t.id == -64) found_arrow_64 = true;
            if (t.id == -65) found_arrow_65 = true;
        }
        TEST_CHECK_MSG(found_arrow_64 && found_arrow_65,
                       "Map010 floating nav arrows Pic #64/#65 not exported as -64/-65 targets");
        TEST_CHECK_MSG(rt2.missing_asset_count() == 0u && rt2.known_missing_asset_count() == 0u,
                       "4 broken skill aliases must resolve to real English icons with 0 missing assets!");

        // Verify read-only MvGameplayMode switches (HSceneGauge / FishingHit / RightPanelPage2)
        TEST_CHECK_MSG(rt2.eval_script("$gameSwitches.setValue(41, true); $gameSwitches.setValue(5, true);", err), err);
        rt2.query_ui_input_state(ui10);
        TEST_CHECK(ui10.gameplay_mode == MvGameplayMode::HSceneGauge && ui10.is_gauge_locked && !ui10.can_tasukete);

        TEST_CHECK_MSG(rt2.eval_script("$gameSwitches.setValue(41, false); $gameSwitches.setValue(602, true); $gameSwitches.setValue(603, true);", err), err);
        rt2.query_ui_input_state(ui10);
        TEST_CHECK(ui10.gameplay_mode == MvGameplayMode::FishingHit);

        TEST_CHECK_MSG(rt2.eval_script("$gameSwitches.setValue(602, false); $gameSwitches.setValue(603, false); $gameSwitches.setValue(3, true); $gameVariables.setValue(20, 2);", err), err);
        rt2.query_ui_input_state(ui10);
        TEST_CHECK(ui10.gameplay_mode == MvGameplayMode::RightPanelPage2 && ui10.right_panel_page == 2);

        // Fallback MvSceneExtractor::extract (updateTransform under JsStackTopGuard)
        MvRenderFrame ext_f;
        TEST_CHECK(rt2.extract_frame(ext_f, /*allow_gpu_hold=*/false));
        TEST_CHECK(!ext_f.commands.empty());

        // 13. Performance & fidelity regression suite on real Map010 / plugins:
        //     - Blank Sprite_Character preserves Frame-1 _size=[48,48] (MessageWindowPopup) & culls on Frame 2+
        //     - Transparent Window (opacity=0) defers _refreshBack/_refreshFrame and flushes on opacity=255
        //     - JsonEx.stringify($gameMap) has ZERO _winter* cache properties (100% vanilla .rpgsave schema)
        //     - Chronus addTime(0) is a no-op while addTime(60) advances time & refreshes Window_Chronus
        //     - C++ W.fastStepList matches exact MV semantics for 111/411/119/121/122 + string var fallback
        //     - Deferred PictureZIndex sorts once cleanly via _winterFlushPictureZSort
        std::string perf_chk;
        TEST_CHECK_MSG(rt2.eval_to_string(
            "(function(){"
            // (a) Tilemap active-child culling + Frame-1 _size=[48,48] preservation
            " var tm = SceneManager._scene._spriteset._tilemap;"
            " var actOk = !!(tm && Array.isArray(tm._winterActiveCh) && tm._winterActiveCh.length < tm.children.length);"
            " var blankSizeOk = false;"
            " for (var i = 0; i < tm.children.length; i++) {"
            "   var sc = tm.children[i];"
            "   if (sc && sc._character && !sc._character._characterName && !sc._character._tileId) {"
            "     if (sc._character._size && sc._character._size[0] === 48 && sc._character._size[1] === 48) { blankSizeOk = true; break; }"
            "   }"
            " }"
            // (b) Transparent Window (opacity=0) skips blt, then flushes when opacity -> 255 + LRU reuses bitmap
            " var w1 = new Window_Base(0, 0, 200, 100);"
            " w1.opacity = 0; w1._refreshAllParts(); w1.updateTransform();"
            " var defSkipped = !!w1._winterBackFrameDeferred;"
            " w1.opacity = 255; w1.updateTransform();"
            " var defFlushed = !w1._winterBackFrameDeferred && !!(w1._windowBackSprite && w1._windowBackSprite.bitmap);"
            " var w2 = new Window_Base(0, 0, 200, 100);"
            " w2.opacity = 255; w2._refreshAllParts(); w2.updateTransform();"
            " var lruShared = !!(w1._windowBackSprite.bitmap && w2._windowBackSprite.bitmap && w1._windowBackSprite.bitmap === w2._windowBackSprite.bitmap);"
            // (c) Save JSON cleanliness: ZERO _winter* own keys on $gameMap & JsonEx.stringify succeeds cleanly
            " var gmKeys = Object.keys($gameMap);"
            " var cleanSave = (typeof JsonEx.stringify($gameMap) === 'string') && gmKeys.every(function(k){ return k.indexOf('_winter') < 0; });"
            // (d) Chronus addTime(0) no-op vs addTime(60) real advance
            " var ch = $gameSystem.chronus();"
            " var t0 = ch.getMinute() + ch.getHour() * 60;"
            " ch.addTime(0);"
            " var tNoop = ch.getMinute() + ch.getHour() * 60;"
            " ch.addTime(60);"
            " var tAdv = ch.getMinute() + ch.getHour() * 60;"
            " var chronusOk = (t0 === tNoop) && (tAdv !== t0);"
            // (e) C++ fastStepList + Game_Interpreter 111/411/119/121/122/string-var exactness
            " $gameSwitches.setValue(901, true);"
            " $gameVariables.setValue(901, 42);"
            " $gameVariables.setValue(902, 'hello');"
            " var gi = new Game_Interpreter();"
            " gi.setup(["
            "   {code:111, indent:0, parameters:[0, 901, 0]},"
            "     {code:111, indent:1, parameters:[1, 901, 0, 42, 0]},"
            "       {code:122, indent:2, parameters:[903, 903, 0, 0, 77]},"
            "     {code:411, indent:1, parameters:[]},"
            "       {code:122, indent:2, parameters:[903, 903, 0, 0, 99]},"
            "     {code:412, indent:1, parameters:[]},"
            "   {code:412, indent:0, parameters:[]},"
            "   {code:111, indent:0, parameters:[1, 902, 0, 0, 5]},"
            "     {code:122, indent:1, parameters:[904, 904, 0, 0, 55]},"
            "   {code:412, indent:0, parameters:[]},"
            "   {code:119, indent:0, parameters:['END_LBL']},"
            "   {code:122, indent:0, parameters:[903, 903, 0, 0, -1]},"
            "   {code:118, indent:0, parameters:['END_LBL']},"
            "   {code:0, indent:0, parameters:[]}"
            " ], 0);"
            " gi.update();"
            " var yieldAfter119 = (gi.isRunning() === true && $gameVariables.value(903) === 77 && $gameVariables.value(904) === 55);"
            " gi.update();"
            " var fastOk = (yieldAfter119 && !gi.isRunning() && $gameVariables.value(903) === 77 && $gameVariables.value(904) === 55);"
            // (f) Deferred PictureZIndex flush sorts pictureContainer accurately
            " (new Game_Interpreter()).pluginCommand('PictureZIndex', ['64', '250']);"
            " var dirtyFlag = !!SceneManager._scene._spriteset._pictureContainer._winterZDirty;"
            " globalThis._winterFlushPictureZSort(SceneManager._scene._spriteset);"
            " var pziCh = SceneManager._scene._spriteset._pictureContainer.children;"
            " var lastPicId = pziCh.length > 0 ? pziCh[pziCh.length - 1]._pictureId : -1;"
            " var pziOk = dirtyFlag && !SceneManager._scene._spriteset._pictureContainer._winterZDirty && (lastPicId === 64);"
            // (g) Closed FTKR_ExMessageWindow2 windows open lazily on demand (sub-windows stay lazy!),
            //     MessageWindowHidden hideAllWindow/showAllWindow handles null lazy Ex windows safely,
            //     and Window_Base.createContents reuses same-size contents preserving Moji_outline!
            " var emwOk = false;"
            " if (typeof $gameMessageEx !== 'undefined' && $gameMessageEx && $gameMessageEx.window) {"
            "   var sc10 = SceneManager._scene;"
            "   var lazyBefore = !(sc10._messageExWindows && sc10._messageExWindows[3]);"
            "   if (sc10._messageWindow && sc10._messageWindow.hideAllWindow && sc10._messageWindow.showAllWindow) {"
            "     sc10._messageWindow.hideAllWindow();"
            "     sc10._messageWindow.showAllWindow();"
            "   }"
            "   $gameMessageEx.window(3).add('test_open');"
            "   var ex3 = sc10._messageExWindows && sc10._messageExWindows[3];"
            "   var subLazy = !!(ex3 && ex3._choiceWindow === null && ex3._goldWindow === null && ex3._numberWindow === null && ex3._itemWindow === null);"
            "   sc10._windowLayer.update();"
            "   emwOk = lazyBefore && subLazy && !!($gameMessageEx.window(3).hasText() || ex3._opening || ex3._openness > 0);"
            "   $gameMessageEx.window(3).terminate();"
            " }"
            " var wReuse = new Window_Base(0, 0, 180, 90);"
            " var cPrev = wReuse.contents;"
            " var prevOw = cPrev.outlineWidth;"
            " cPrev.outlineWidth = 99;"
            " wReuse.createContents();"
            " var reuseOk = (wReuse.contents === cPrev) && (wReuse.contents.outlineWidth === prevOw);"
            // (h) #69 P1-5 FTKR_SkillTreeSystem 'Display Get Sp' localized,
            //     #69 P1-1 Window.updateTransform calls _updatePauseSign when _pauseSignToTail,
            //     #68 P1-1 setupStartingMapEvent calls clearMessagePopupEx(0),
            //     #69 P1-4B D_TEXT double-space transform,
            //     #68 P2-6/P2-8 no _winterFromHover on $gameMap._interpreter & D_TEXT angle/tone guard,
            //     #70 P0-B SceneManager.snapForBackground skipped when nextScene is Scene_Map
            " var spFmtOk = (PluginManager.parameters('FTKR_SkillTreeSystem')['Display Get Sp'] === '\xE8\x8E\xB7\xE5\xBE\x97\xE4\xBA\x86 %1 \xE7\x82\xB9%2\xEF\xBC\x81');"
            " var tailCalled = 0;"
            " var wTail = new Window_Base(0, 0, 120, 60);"
            " wTail.visible = true; wTail.openness = 255; wTail.pause = false; wTail._pauseSignToTail = true;"
            " wTail._updatePauseSign = function(){ tailCalled++; };"
            " wTail.updateTransform();"
            " var tailOk = (tailCalled === 1);"
            " var clrPopArg = -1;"
            " var origClrPop = $gameSystem.clearMessagePopupEx;"
            " $gameSystem.clearMessagePopupEx = function(id){ clrPopArg = id; return origClrPop.call(this, id); };"
            " var evStart = $gameMap.events()[0];"
            " evStart._starting = true;"
            " $gameMap.setupStartingMapEvent();"
            " $gameMap._interpreter.clear();"
            " $gameSystem.clearMessagePopupEx = origClrPop;"
            " var clrPopOk = (clrPopArg === 0);"
            " var origTransform = __winter.transformText;"
            " var dtextSaw = '';"
            " __winter.transformText = function(s){ dtextSaw = s; return s.replace('\xE9\xBC\xA0\xE6\xA0\x87\xE5\x8F\xB3\xE9\x94\xAE', 'B\xE9\x94\xAE'); };"
            " (new Game_Interpreter()).pluginCommand('D_TEXT', ['', '\\\\c[14]\xE9\xBC\xA0\xE6\xA0\x87\xE5\x8F\xB3\xE9\x94\xAE\xEF\xBC\x9A\xE7\xBB\x93\xE6\x9D\x9F', '14']);"
            " __winter.transformText = origTransform;"
            " var dtextOk = (dtextSaw.indexOf('\xE9\xBC\xA0\xE6\xA0\x87\xE5\x8F\xB3\xE9\x94\xAE\xEF\xBC\x9A\xE7\xBB\x93\xE6\x9D\x9F') >= 0 && $gameScreen.dTextValue && $gameScreen.dTextValue.indexOf('B\xE9\x94\xAE') >= 0);"
            " $gameScreen.clearDTextPicture();"
            " var noHoverOwnKey = !Object.prototype.hasOwnProperty.call($gameMap._interpreter, '_winterFromHover');"
            " $gameScreen.setDTextPicture('hello', 20);"
            " $gameScreen.showPicture(70, '', 0, 10, 10, 100, 100, 255, 0);"
            " $gameScreen.picture(70)._angle = 45;"
            " $gameScreen.setDTextPicture('hello', 20);"
            " $gameScreen.showPicture(70, '', 0, 10, 10, 100, 100, 255, 0);"
            " var angleGuardOk = ($gameScreen.picture(70)._angle === 0);"
            " $gameScreen.erasePicture(70);"
            " var prevSnap = SceneManager._backgroundBitmap;"
            " SceneManager._nextScene = Object.create(Scene_Map.prototype);"
            " SceneManager._backgroundBitmap = { _sentinel: 1 };"
            " SceneManager.snapForBackground();"
            " var snapSkipOk = !!(SceneManager._backgroundBitmap && SceneManager._backgroundBitmap._sentinel === 1);"
            " SceneManager._nextScene = null;"
            " SceneManager._backgroundBitmap = prevSnap;"
            // (i) #70 P1-10 real-game LZString bit-exact match against original JS LZString
            " var sampleSaveJson = JsonEx.stringify($gameSystem);"
            " var lzNative = LZString.compressToBase64(sampleSaveJson);"
            " var lzOrig = LZString._winterOrigCompressToBase64(sampleSaveJson);"
            " var lzExactOk = (lzNative === lzOrig) && (LZString.decompressFromBase64(lzOrig) === sampleSaveJson) && (LZString._winterOrigDecompressFromBase64(lzNative) === sampleSaveJson);"
            // (j) #68 P2-2 code 117 checkOverflow + overridden updateChild
            " var ovfCaught = false;"
            " var giOvf = new Game_Interpreter(99);"
            " giOvf.setup([{code:117, indent:0, parameters:[1]}, {code:0, indent:0, parameters:[]}], 0);"
            " try { giOvf.update(); } catch (e) { ovfCaught = (String(e).indexOf('exceeded') >= 0); }"
            " var ucCalled = 0;"
            " var giUc = new Game_Interpreter(0);"
            " giUc.setup([{code:0, indent:0, parameters:[]}], 0);"
            " giUc.updateChild = function(){ ucCalled++; return false; };"
            " giUc.update();"
            " var interpGuardOk = (ovfCaught && ucCalled >= 1);"
            // (k) #70 P0-D Full-RAM large-map LRU cache hit on Map010
            " var dm10 = $dataMap;"
            " DataManager.loadMapData(10);"
            " var mapLruOk = ($dataMap === dm10);"
            // (l) #70 P1-8 PictureZIndex flush updates _winterActiveCh Z-order
            " globalThis._winterSyncPictureContainerActive(SceneManager._scene._spriteset);"
            " var actPics = SceneManager._scene._spriteset._pictureContainer._winterActiveCh;"
            " var pziActOk = !!(Array.isArray(actPics) && actPics.length > 0 && actPics[actPics.length - 1]._pictureId === 64);"
            // (m) #102 P0-1 Lazy Window_MessageEx preserves GraphicalDesignMode ContainerProperties.json
            //     vanilla WindowLayer indices: Message(0)=51 (width==745, not 465!), Ex(4)=16, Ex(8)=36,
            //     ChoiceListEx(1)=3, EventItemEx(3)=15.
            " var msg0 = SceneManager._scene._messageWindow;"
            " var msg0WidthOk = !!(msg0 && msg0.width === 745 && msg0._winterVanillaWinIdx === 51);"
            " var wEx4 = SceneManager._scene._winterEnsureExWindow(4);"
            " var emw4LayoutOk = !!(wEx4 && wEx4.x === 164 && wEx4.y === 283 && wEx4.width === 745 && wEx4.height === 180 && wEx4.opacity === 0 && Number(wEx4._customFontSize) === 20 && wEx4._positionLock === true);"
            " var wEx8 = SceneManager._scene._winterEnsureExWindow(8);"
            " var emw8LayoutOk = !!(wEx8 && wEx8.x === 0 && wEx8.y === 280 && wEx8.width === 745 && wEx8.height === 180 && wEx8.opacity === 0 && Number(wEx8._customFontSize) === 20 && wEx8._positionLock === true);"
            " var wEx1Ch = SceneManager._scene._winterEnsureExWindow(1)._winterEnsureChoice();"
            " var emw1ChoiceOk = !!(wEx1Ch && wEx1Ch._winterVanillaWinIdx === 3 && wEx1Ch.x === 147 && wEx1Ch.y === 242 && Number(wEx1Ch._customFontSize) === 20 && wEx1Ch._positionLock === true);"
            " var wEx3It = SceneManager._scene._winterEnsureExWindow(3)._winterEnsureItem();"
            " var emw3ItemOk = !!(wEx3It && wEx3It.x === 170 && wEx3It.y === 193 && wEx3It.width === 180 && wEx3It.height === 154 && Number(wEx3It._customFontSize) === 12 && Number(wEx3It._customPadding) === 5);"
            // (n) Vanilla MV 1.6.1 code 119 1-frame yield prevents same-frame CE0163->Sw[78]->CE0168
            //     self-cancel on BOTH fastStepList and JS fallback paths, plus direct command119().
            " var origTrig = TouchInput.isTriggered;"
            " var mockTrig = true;"
            " TouchInput.isTriggered = function(){ return mockTrig; };"
            " var ce163List = ["
            "   {code:119, indent:0, parameters:['ENABLE_SWAP']},"
            "   {code:121, indent:0, parameters:[978, 978, 1]},"
            "   {code:118, indent:0, parameters:['ENABLE_SWAP']},"
            "   {code:121, indent:0, parameters:[978, 978, 0]},"
            "   {code:0, indent:0, parameters:[]}"
            " ];"
            " var ce168List = ["
            "   {code:111, indent:0, parameters:[0, 978, 0]},"
            "     {code:111, indent:1, parameters:[12, 'TouchInput.isTriggered()']},"
            "       {code:121, indent:2, parameters:[978, 978, 1]},"
            "     {code:412, indent:1, parameters:[]},"
            "   {code:412, indent:0, parameters:[]},"
            "   {code:0, indent:0, parameters:[]}"
            " ];"
            " $gameSwitches.setValue(978, false);"
            " var gi163 = new Game_Interpreter();"
            " var gi168 = new Game_Interpreter();"
            " gi163.setup(ce163List, 0);"
            " mockTrig = true;"
            " gi163.update();"
            " var f1FastOk = (gi163.isRunning() === true && !$gameSwitches.value(978));"
            " gi168.setup(ce168List, 0); gi168.update();"
            " mockTrig = false;"
            " gi163.update();"
            " gi168.setup(ce168List, 0); gi168.update();"
            " var ce119FastOk = f1FastOk && !gi163.isRunning() && $gameSwitches.value(978);"
            // JS fallback path (swData === null bypasses W.fastStepList -> hits JS `else if (code === 119)`)
            " $gameSwitches.setValue(978, false);"
            " var savedSwObj = $gameSwitches;"
            " $gameSwitches = { value: function(id){ return !!savedSwObj.value(id); }, setValue: function(id, v){ savedSwObj.setValue(id, v); } };"
            " var gi163Fb = new Game_Interpreter();"
            " var gi168Fb = new Game_Interpreter();"
            " gi163Fb.setup(ce163List, 0);"
            " mockTrig = true;"
            " gi163Fb.update();"
            " var f1FbOk = (gi163Fb.isRunning() === true && !$gameSwitches.value(978));"
            " gi168Fb.setup(ce168List, 0); gi168Fb.update();"
            " mockTrig = false;"
            " gi163Fb.update();"
            " gi168Fb.setup(ce168List, 0); gi168Fb.update();"
            " var ce119FbOk = f1FbOk && !gi163Fb.isRunning() && $gameSwitches.value(978);"
            " $gameSwitches = savedSwObj;"
            " $gameSwitches.setValue(978, false);"
            " TouchInput.isTriggered = origTrig;"
            // Direct command119() check: forward -> false, backward -> false, missing -> true
            " var giCmd = new Game_Interpreter();"
            " giCmd.setup([{code:118,indent:0,parameters:['BACK']},{code:119,indent:0,parameters:['FWD']},{code:118,indent:0,parameters:['FWD']},{code:0,indent:0,parameters:[]}], 0);"
            " giCmd._index = 1; giCmd._params = ['FWD']; var cmdFwd = (giCmd.command119() === false && giCmd._index === 2);"
            " giCmd._index = 2; giCmd._params = ['BACK']; var cmdBwd = (giCmd.command119() === false && giCmd._index === 0);"
            " giCmd._index = 1; giCmd._params = ['NO_SUCH']; var cmdMiss = (giCmd.command119() === true);"
            " var code119YieldOk = (ce119FastOk && ce119FbOk && cmdFwd && cmdBwd && cmdMiss);"
            " return [actOk, blankSizeOk, defSkipped, defFlushed, lruShared, cleanSave, chronusOk, fastOk, pziOk, emwOk, reuseOk, spFmtOk, tailOk, clrPopOk, dtextOk, noHoverOwnKey, angleGuardOk, snapSkipOk, lzExactOk, interpGuardOk, mapLruOk, pziActOk, msg0WidthOk, emw4LayoutOk, emw8LayoutOk, emw1ChoiceOk, emw3ItemOk, code119YieldOk].map(function(x){return x?'1':'0';}).join('');"
            "})()", perf_chk, err), err);
        TEST_CHECK_MSG(perf_chk == "1111111111111111111111111111", "Perf/stability regression bitmask failed: " + perf_chk);
        TEST_CHECK_MSG(rt2.js_error_count() == 0u, rt2.last_error());

        // 14. Real-asset CE 193 (射精後の数値反映処理) regression (#181 / #185 P0):
        //     Verify Var[436] = 0, 3, 10 with Var[432] = 10 all terminate cleanly in exact
        //     vanilla MV frame counts (2 / 6 / 20 frames) with EXACTLY 1 CE 65 call and zero 0-point spam,
        //     on BOTH C++ fastStepList AND JS fallback paths!
        std::string ce193_chk;
        TEST_CHECK_MSG(rt2.eval_to_string(
            "(function(){"
            " var origPc = Game_Interpreter.prototype.pluginCommand;"
            " var showInfos = [];"
            " Game_Interpreter.prototype.pluginCommand = function(cmd, args) {"
            "   if (cmd === 'ShowInfo') showInfos.push((args || []).join(' '));"
            "   return origPc.call(this, cmd, args);"
            " };"
            " function runCe193(initLust, forceJsFallback) {"
            "   showInfos.length = 0;"
            "   var ce65Calls = 0;"
            "   var ce65Orig = $dataCommonEvents[65];"
            "   var wrappedCe65 = { id: 65, list: ce65Orig.list };"
            "   var origSetup = Game_Interpreter.prototype.setup;"
            "   Game_Interpreter.prototype.setup = function(list, evId) {"
            "     if (list === ce65Orig.list) ce65Calls++;"
            "     return origSetup.call(this, list, evId);"
            "   };"
            "   $gameSwitches.setValue(679, true);"
            "   $gameSwitches.setValue(1178, true);"
            "   $gameVariables.setValue(1155, 0);"
            "   $gameVariables.setValue(432, 10);"
            "   $gameVariables.setValue(436, initLust);"
            "   $gameVariables.setValue(534, 0);"
            "   $gameVariables.setValue(440, 0);"
            "   var savedSw = $gameSwitches;"
            "   if (forceJsFallback) {"
            "     $gameSwitches = { value: function(id){ return savedSw.value(id); }, setValue: function(id, v){ savedSw.setValue(id, v); } };"
            "   }"
            "   var gi = new Game_Interpreter(0);"
            "   gi.setup($dataCommonEvents[193].list, 25);"
            "   var frames = 0;"
            "   while (gi.isRunning() && frames < 60) {"
            "     Graphics.frameCount++;"
            "     gi.update();"
            "     frames++;"
            "   }"
            "   $gameSwitches = savedSw;"
            "   Game_Interpreter.prototype.setup = origSetup;"
            "   void wrappedCe65;"
            "   return (!gi.isRunning() && ce65Calls === 1 && showInfos.length === 2 &&"
            "           $gameVariables.value(432) === 0 && $gameVariables.value(534) === 0 &&"
            "           $gameVariables.value(436) === 0) ? frames : -frames;"
            " }"
            " var f0 = runCe193(0, false);"
            " var f3 = runCe193(3, false);"
            " var f10 = runCe193(10, false);"
            " var f0Fb = runCe193(0, true);"
            " Game_Interpreter.prototype.pluginCommand = origPc;"
            " return f0 + ',' + f3 + ',' + f10 + ',' + f0Fb;"
            "})()", ce193_chk, err), err);
        TEST_CHECK_MSG(ce193_chk == "2,6,20,2",
                       "Real-asset CE 193 must finish in 2/6/20 frames (fast) & 2 frames (JS fallback) with 1 CE 65 call; got: " + ce193_chk);

        // 15. Real-asset dynamic Bitmap immediate destruction (no JS_RunGC) + destroyed_surfaces drain
        //     EVEN on hold_previous_frame == true frames (#186 P1-1):
        {
            MvRenderFrame f_drain;
            TEST_CHECK(rt2.extract_frame(f_drain, /*allow_gpu_hold=*/true)); // flush prior destroyed IDs
            const std::size_t live_before = rt2.bridge().live_surface_count();
            std::string bmp_chk;
            TEST_CHECK_MSG(rt2.eval_to_string(
                "(function(){"
                " var b = new Bitmap(64, 32);"
                " b.fillAll('#ffffff');"
                " var ctxCanvasOk = (b._context.canvas === b._canvas);"
                " b = null;"
                " return ctxCanvasOk ? '1' : '0';"
                "})()", bmp_chk, err), err);
            TEST_CHECK_MSG(bmp_chk == "1", "Dynamic Bitmap ctx.canvas WeakRef getter failed");
            TEST_CHECK_MSG(rt2.bridge().live_surface_count() == live_before,
                           "Dropping dynamic Bitmap must destroy C++ surface immediately without JS_RunGC!");
            // Trigger hold_previous_frame == true by marking SceneManager._nextScene non-null
            TEST_CHECK_MSG(rt2.eval_script("SceneManager._nextScene = {};", err), err);
            MvRenderFrame f_hold;
            TEST_CHECK(rt2.extract_frame(f_hold, /*allow_gpu_hold=*/true));
            TEST_CHECK_MSG(rt2.eval_script("SceneManager._nextScene = null;", err), err);
            TEST_CHECK_MSG(f_hold.hold_previous_frame, "Expected hold_previous_frame == true during transition");
            TEST_CHECK_MSG(!f_hold.destroyed_surfaces.empty(),
                           "extract_frame must drain destroyed_surfaces EVEN when hold_previous_frame == true");
        }
        TEST_CHECK_MSG(rt2.js_error_count() == 0u, rt2.last_error());

        // 16. Universal P_CALL_CE opaque + unoccluded hit-point resolution on real clean_v104 assets (#203):
        //     - Map010 Pic #70 across ALL 6 hollow Time_* plates (Time_Morning..Time_SaveRoom)
        //     - Map010 household heroine MAP1/D_1_Kitchen_sinksideTall0_0000 (Pic #20)
        //     - NormalHub afterglow General_Yui/A_Yui_Mango0_Ya1_0000 (Pic #31)
        //     - SleepDrag Glide_(footJudgment) (#28 wrapping around #27 Glide_Yui(partJudgment)) & Glide_(footJudgment2)
        {
            auto wait_pics_ready = [&](const char* pids_js) {
                for (int f = 0; f < 180; ++f) {
                    rt2.step_frame();
                    std::string rdy;
                    if (rt2.eval_to_string(
                            std::string("(function(){ var ids=") + pids_js +
                                "; var chs=SceneManager._scene._spriteset._pictureContainer.children;"
                                " for (var k=0;k<ids.length;k++){ var ok=false; for (var i=0;i<chs.length;i++){"
                                " var sp=chs[i]; if(sp && sp._pictureId===ids[k] && sp.bitmap && sp.bitmap.isReady() && sp.bitmap.width>1){ ok=true; break; } }"
                                " if(!ok) return '0'; } return '1'; })()",
                            rdy, err) && rdy == "1") {
                        rt2.step_frames(2);
                        return true;
                    }
                }
                return false;
            };

            auto query_pcc_alpha = [&](int pid, float hx, float hy) -> int {
                const int rx = static_cast<int>(std::floor(hx + 0.5f));
                const int ry = static_cast<int>(std::floor(hy + 0.5f));
                std::string alpha_s;
                const std::string expr =
                    "(function(){ var chs=SceneManager._scene._spriteset._pictureContainer.children;"
                    " for (var i=0;i<chs.length;i++){ var sp=chs[i];"
                    "  if(sp && sp._pictureId===" + std::to_string(pid) + " && sp.bitmap){"
                    "   var dx=(" + std::to_string(rx) + ")-sp.x, dy=(" + std::to_string(ry) + ")-sp.y;"
                    "   var sin=Math.sin(-sp.rotation), cos=Math.cos(-sp.rotation);"
                    "   var bx=Math.floor(dx*cos+dy*-sin)/sp.scale.x + sp.anchor.x*sp.width;"
                    "   var by=Math.floor(dx*sin+dy*cos)/sp.scale.y + sp.anchor.y*sp.height;"
                    "   return String(sp.bitmap.getAlphaPixel(bx, by));"
                    "  } } return '-1'; })()";
                TEST_CHECK_MSG(rt2.eval_to_string(expr, alpha_s, err), err);
                return std::atoi(alpha_s.c_str());
            };

            TEST_CHECK_MSG(rt2.eval_script(
                "(function(){"
                " $gameMap.events().forEach(function(e){ if (e && e.page() && e.page().trigger >= 3) e.erase(); });"
                " $gameSwitches.setValue(1, false);"
                " $gameSwitches.setValue(3, false);"
                " $gameSwitches.setValue(7, false);"
                " $gameSwitches.setValue(41, false);"
                " $gameSwitches.setValue(78, false);"
                " $gameSwitches.setValue(301, false);"
                " $gameVariables.setValue(20, 0);"
                " $gameMap._interpreter.clear();"
                " for (var p = 1; p <= 100; ++p) $gameScreen.erasePicture(p);"
                " $gameScreen._pictureCidArray = [];"
                "})()", err), err);
            rt2.step_frames(2);

            // (a) All 6 hollow Map010 Pic #70 Time_* plates at canonical (580, 350)
            const char* kHollowTimePlates[] = {
                "Time_Morning",
                "Time_Afternoon",
                "Time_Evening",
                "Time_Night",
                "Time_Mindnight",
                "Time_SaveRoom",
            };
            for (const char* plate : kHollowTimePlates) {
                TEST_CHECK_MSG(rt2.eval_script(
                    std::string("(function(){") +
                        " $gameScreen.showPicture(70, '" + plate + "', 0, 580, 350, 100, 100, 255, 0);"
                        " $gameScreen.setPictureCallCommon(70, 220, 1, null);"
                        " $gameScreen.setPictureCallCommon(70, 221, 4, null);"
                        "})()", err), err);
                TEST_CHECK_MSG(wait_pics_ready("[70]"), std::string("Timed out loading ") + plate);

                MvUiInputState ui_plate{};
                rt2.query_ui_input_state(ui_plate);
                const MvInteractiveTarget* t70 = nullptr;
                for (const auto& t : ui_plate.targets) {
                    if (t.id == 70) {
                        t70 = &t;
                        break;
                    }
                }
                TEST_CHECK_MSG(t70 != nullptr, std::string("Pic #70 missing for ") + plate);
                TEST_CHECK_MSG(t70->has_custom_click,
                               std::string("Hollow plate ") + plate + " must set has_custom_click == true");
                // Focus rect must stay unchanged at clamped (580..745, 350..396)
                TEST_CHECK_MSG(std::fabs(t70->rect.x - 580.0f) <= 2.0f &&
                                   std::fabs((t70->rect.x + t70->rect.w) - 745.0f) <= 2.0f,
                               std::string("Pic #70 rect altered for ") + plate);
                const int alpha70 = query_pcc_alpha(70, t70->hit_x(), t70->hit_y());
                TEST_CHECK_MSG(alpha70 > 0,
                               std::string("Pic #70 ") + plate + " getAlphaPixel at rounded (hit_x,hit_y) must be > 0, got " +
                                   std::to_string(alpha70));
            }

            // Live hover + click verification on Time_Morning Pic #70 via PictureCallCommon
            {
                TEST_CHECK_MSG(rt2.eval_script(
                    "(function(){"
                    " $gameScreen.showPicture(70, 'Time_Morning', 0, 580, 350, 100, 100, 255, 0);"
                    " $gameScreen.setPictureCallCommon(70, 220, 1, null);"
                    " $gameScreen.setPictureCallCommon(70, 221, 4, null);"
                    " globalThis.__pic70FiredCids = [];"
                    " globalThis.__origOnTouchPic70 = Game_Temp.prototype.onTouchPicture;"
                    " Game_Temp.prototype.onTouchPicture = function(cid, pid) {"
                    "   if (pid === 70) globalThis.__pic70FiredCids.push(cid);"
                    "   return globalThis.__origOnTouchPic70.call(this, cid, pid);"
                    " };"
                    "})()", err), err);
                TEST_CHECK_MSG(wait_pics_ready("[70]"), "Timed out loading Time_Morning for live click");
                MvUiInputState ui_tm{};
                rt2.query_ui_input_state(ui_tm);
                const MvInteractiveTarget* t70 = nullptr;
                for (const auto& t : ui_tm.targets) {
                    if (t.id == 70) {
                        t70 = &t;
                        break;
                    }
                }
                TEST_CHECK(t70 != nullptr && t70->has_custom_click);
                // Move pointer off #70 first so onFocus (trigger 4 -> CE 221) transitions cleanly
                rt2.send_mouse_move(10.0f, 10.0f);
                rt2.step_frames(2);
                rt2.send_mouse_move(t70->hit_x(), t70->hit_y());
                rt2.step_frames(2);
                rt2.send_mouse_click(t70->hit_x(), t70->hit_y(), 0, 2);
                rt2.step_frames(2);
                std::string fired_str;
                TEST_CHECK_MSG(rt2.eval_to_string(
                    "(function(){"
                    " Game_Temp.prototype.onTouchPicture = globalThis.__origOnTouchPic70;"
                    " $gameMap._interpreter.clear();"
                    " $gameTemp.clearPictureCallInfo();"
                    " $gameSwitches.setValue(7, false);"
                    " var arr = globalThis.__pic70FiredCids || [];"
                    " return (arr.indexOf(221) >= 0 ? '1' : '0') + ':' + (arr.indexOf(220) >= 0 ? '1' : '0');"
                    "})()", fired_str, err), err);
                TEST_CHECK_MSG(fired_str == "1:1",
                               "Time_Morning Pic #70 hit point must fire BOTH hover CE 221 and click CE 220; got " + fired_str);
            }

            // (b) MAP1/D_1_Kitchen_sinksideTall0_0000 (Pic #20)
            TEST_CHECK_MSG(rt2.eval_script(
                "(function(){"
                " $gameScreen.erasePicture(70);"
                " $gameScreen._pictureCidArray = [];"
                " $gameScreen.showPicture(20, 'pictures/MAP1/D_1_Kitchen_sinksideTall0_0000', 0, 0, 0, 100, 100, 255, 0);"
                " $gameScreen.setPictureCallCommon(20, 9, 1, null);"
                " $gameScreen.setPictureCallCommon(20, 10, 4, null);"
                "})()", err), err);
            TEST_CHECK_MSG(wait_pics_ready("[20]"), "Timed out loading D_1_Kitchen_sinksideTall0_0000");
            {
                MvUiInputState ui20{};
                rt2.query_ui_input_state(ui20);
                const MvInteractiveTarget* t20 = nullptr;
                for (const auto& t : ui20.targets) {
                    if (t.id == 20) {
                        t20 = &t;
                        break;
                    }
                }
                TEST_CHECK_MSG(t20 != nullptr && t20->has_custom_click,
                               "D_1_Kitchen_sinksideTall0_0000 must resolve custom opaque click point");
                const int alpha20 = query_pcc_alpha(20, t20->hit_x(), t20->hit_y());
                TEST_CHECK_MSG(alpha20 > 0,
                               "D_1_Kitchen_sinksideTall0_0000 getAlphaPixel must be > 0, got " +
                                   std::to_string(alpha20));
            }

            // (c) NormalHub afterglow General_Yui/A_Yui_Mango0_Ya1_0000 (Pic #31, Sw[41]=OFF -> no couple merge!)
            TEST_CHECK_MSG(rt2.eval_script(
                "(function(){"
                " $gameScreen.erasePicture(20);"
                " $gameScreen._pictureCidArray = [];"
                " $gameScreen.showPicture(31, 'pictures/General_Yui/A_Yui_Mango0_Ya1_0000', 0, 0, 0, 100, 100, 255, 0);"
                " $gameScreen.setPictureCallCommon(31, 163, 1, null);"
                " $gameScreen.setPictureCallCommon(31, 164, 11, null);"
                "})()", err), err);
            TEST_CHECK_MSG(wait_pics_ready("[31]"), "Timed out loading A_Yui_Mango0_Ya1_0000");
            {
                MvUiInputState ui31{};
                rt2.query_ui_input_state(ui31);
                TEST_CHECK(ui31.gameplay_mode == MvGameplayMode::NormalHub);
                const MvInteractiveTarget* t31 = nullptr;
                for (const auto& t : ui31.targets) {
                    if (t.id == 31) {
                        t31 = &t;
                        break;
                    }
                }
                TEST_CHECK_MSG(t31 != nullptr && t31->has_custom_click,
                               "A_Yui_Mango0_Ya1_0000 in NormalHub must resolve custom opaque click point");
                const int alpha31 = query_pcc_alpha(31, t31->hit_x(), t31->hit_y());
                TEST_CHECK_MSG(alpha31 > 0,
                               "A_Yui_Mango0_Ya1_0000 getAlphaPixel must be > 0, got " +
                                   std::to_string(alpha31));
            }

            // (d) SleepDrag Glide_(footJudgment) (#28 wrapping around #27 Glide_Yui(partJudgment))
            //     AND Glide_(footJudgment2) (#28)
            TEST_CHECK_MSG(rt2.eval_script(
                "(function(){"
                " $gameScreen.erasePicture(31);"
                " $gameScreen._pictureCidArray = [];"
                " $gameScreen.showPicture(27, 'Glide_Yui(partJudgment)', 0, 0, -550, 100, 100, 1, 0);"
                " $gameScreen.showPicture(28, 'Glide_(footJudgment)', 0, 0, -550, 100, 100, 1, 0);"
                " $gameScreen.setPictureCallCommon(27, 396, 1, null);"
                " $gameScreen.setPictureCallCommon(28, 396, 1, null);"
                "})()", err), err);
            TEST_CHECK_MSG(wait_pics_ready("[27,28]"), "Timed out loading Glide_(footJudgment) + partJudgment");
            {
                MvUiInputState ui_gl{};
                rt2.query_ui_input_state(ui_gl);
                const MvInteractiveTarget* t27 = nullptr;
                const MvInteractiveTarget* t28 = nullptr;
                for (const auto& t : ui_gl.targets) {
                    if (t.id == 27) t27 = &t;
                    if (t.id == 28) t28 = &t;
                }
                TEST_CHECK_MSG(t27 != nullptr && t28 != nullptr, "Expected both Pic #27 and #28 targets");
                TEST_CHECK_MSG(t28->has_custom_click,
                               "U-shaped Glide_(footJudgment) #28 must set has_custom_click == true");
                const int alpha28_on_28 = query_pcc_alpha(28, t28->hit_x(), t28->hit_y());
                const int alpha27_on_28 = query_pcc_alpha(27, t28->hit_x(), t28->hit_y());
                TEST_CHECK_MSG(alpha28_on_28 > 0,
                               "Glide_(footJudgment) #28 getAlphaPixel at (hit_x,hit_y) must be > 0, got " +
                                   std::to_string(alpha28_on_28));
                TEST_CHECK_MSG(alpha27_on_28 == 0,
                               "Glide_(footJudgment) #28 (hit_x,hit_y) must NOT fall onto #27 partJudgment, got alpha27=" +
                                   std::to_string(alpha27_on_28));
                // Also verify #27's own hit point is opaque on #27 and unoccluded by higher-z #28
                const int alpha27_on_27 = query_pcc_alpha(27, t27->hit_x(), t27->hit_y());
                const int alpha28_on_27 = query_pcc_alpha(28, t27->hit_x(), t27->hit_y());
                TEST_CHECK_MSG(alpha27_on_27 > 0 && alpha28_on_27 == 0,
                               "Glide_Yui(partJudgment) #27 hit point must land on #27 unoccluded by #28");
            }

            // Glide_(footJudgment2) (#28)
            TEST_CHECK_MSG(rt2.eval_script(
                "(function(){"
                " $gameScreen.showPicture(27, 'Glide_Yui(partJudgment2)', 0, 0, -550, 100, 100, 1, 0);"
                " $gameScreen.showPicture(28, 'Glide_(footJudgment2)', 0, 0, -550, 100, 100, 1, 0);"
                " $gameScreen.setPictureCallCommon(27, 396, 1, null);"
                " $gameScreen.setPictureCallCommon(28, 396, 1, null);"
                "})()", err), err);
            TEST_CHECK_MSG(wait_pics_ready("[27,28]"), "Timed out loading Glide_(footJudgment2)");
            {
                MvUiInputState ui_gl2{};
                rt2.query_ui_input_state(ui_gl2);
                const MvInteractiveTarget* t28 = nullptr;
                for (const auto& t : ui_gl2.targets) {
                    if (t.id == 28) {
                        t28 = &t;
                        break;
                    }
                }
                TEST_CHECK_MSG(t28 != nullptr && t28->has_custom_click,
                               "Glide_(footJudgment2) #28 must set has_custom_click == true");
                const int alpha28 = query_pcc_alpha(28, t28->hit_x(), t28->hit_y());
                const int alpha27 = query_pcc_alpha(27, t28->hit_x(), t28->hit_y());
                TEST_CHECK_MSG(alpha28 > 0,
                               "Glide_(footJudgment2) #28 getAlphaPixel at (hit_x,hit_y) must be > 0, got " +
                                   std::to_string(alpha28));
                TEST_CHECK_MSG(alpha27 == 0,
                               "Glide_(footJudgment2) #28 (hit_x,hit_y) must NOT fall onto #27, got alpha27=" +
                                   std::to_string(alpha27));
            }

            // Clean up real-asset hitpoint test pictures
            TEST_CHECK_MSG(rt2.eval_script(
                "(function(){"
                " $gameScreen.erasePicture(27);"
                " $gameScreen.erasePicture(28);"
                " $gameScreen._pictureCidArray = [];"
                "})()", err), err);
            rt2.step_frames(2);
            TEST_CHECK_MSG(rt2.js_error_count() == 0u, rt2.last_error());
            TEST_CHECK_MSG(rt2.missing_asset_count() == 0u,
                           "Real-asset PCC hitpoint suite must have 0 missing assets");
            std::printf("[TEST] Real-asset universal PCC hitpoint suite (6x Time_* + MAP1 + _Ya + Glide_footJudgment1/2) OK\n");
        }

        // Also test Wave 11 B11a (Scene_Load.onLoadSuccess silences old SEs BEFORE SoundManager.playLoad)
        // and B12 (SceneManager.snapForBackground 'S' boost balanced on normal, skipped, and throw).
        {
            std::string b11a_chk;
            TEST_CHECK_MSG(rt2.eval_to_string(
                "(function(){"
                " AudioManager.playSe({name: 'Cursor1', volume: 100, pitch: 100, pan: 0});"
                " var hadSeBefore = (AudioManager._seBuffers && AudioManager._seBuffers.length > 0);"
                " var seq = [];"
                " var seCountAtPlayLoad = -1;"
                " var origStopSe = AudioManager.stopSe;"
                " var origPlayLoad = SoundManager.playLoad;"
                " AudioManager.stopSe = function() {"
                "   seq.push('stopSe');"
                "   return origStopSe.apply(this, arguments);"
                " };"
                " SoundManager.playLoad = function() {"
                "   seq.push('playLoad');"
                "   seCountAtPlayLoad = AudioManager._seBuffers ? AudioManager._seBuffers.length : -1;"
                "   return origPlayLoad.apply(this, arguments);"
                " };"
                " var fakeScene = {"
                "   fadeOutAll: function(){},"
                "   reloadMapIfUpdated: function(){},"
                "   _loadSuccess: false"
                " };"
                " var origGoto = SceneManager.goto;"
                " SceneManager.goto = function(){};"
                " try {"
                "   Scene_Load.prototype.onLoadSuccess.call(fakeScene);"
                " } finally {"
                "   SceneManager.goto = origGoto;"
                "   AudioManager.stopSe = origStopSe;"
                "   SoundManager.playLoad = origPlayLoad;"
                " }"
                " return (hadSeBefore ? '1' : '0') + ':' + seq.join(',') + ':' + seCountAtPlayLoad + ':' + (Scene_Load._winterLoadSucceeded ? '1' : '0');"
                "})()", b11a_chk, err), err);
            TEST_CHECK_MSG(b11a_chk == "1:stopSe,playLoad:0:1",
                           "Real-asset B11a Scene_Load.onLoadSuccess must call AudioManager.stopSe() BEFORE SoundManager.playLoad(); got: " + b11a_chk);

            std::vector<std::pair<bool, char>> boost_events;
            int depth = 0;
            rt2.set_boost_scope_cb([&](bool enabled, char reason) {
                boost_events.emplace_back(enabled, reason);
                depth += enabled ? 1 : -1;
            });

            // Normal SceneManager.snapForBackground() -> balanced 'S' boost (at least 1 enable+disable pair)
            TEST_CHECK_MSG(rt2.eval_script(
                "SceneManager._nextScene = null; SceneManager.snapForBackground();", err), err);
            TEST_CHECK_MSG(depth == 0 && !boost_events.empty() &&
                               boost_events.front() == std::make_pair(true, 'S') &&
                               boost_events.back() == std::make_pair(false, 'S'),
                           "Real-asset B12 snapForBackground must bracket with balanced 'S' boost");

            // Skipped Scene_Map -> Scene_Map snapForBackground -> ZERO boost events
            boost_events.clear();
            TEST_CHECK_MSG(rt2.eval_script(
                "var _prevNext = SceneManager._nextScene;"
                "SceneManager._nextScene = Object.create(Scene_Map.prototype);"
                "SceneManager.snapForBackground();"
                "SceneManager._nextScene = _prevNext;", err), err);
            TEST_CHECK_MSG(depth == 0 && boost_events.empty(),
                           "Real-asset B12 skipped Scene_Map snapForBackground must not arm boost");

            // Throwing snapForBackground -> try/finally still balances 'S' boost cleanly
            boost_events.clear();
            std::string throw_chk;
            TEST_CHECK_MSG(rt2.eval_to_string(
                "(function(){"
                " var origSnap = SceneManager.snap;"
                " SceneManager.snap = function() { throw new Error('snap_boom'); };"
                " var caught = false;"
                " try { SceneManager.snapForBackground(); } catch (e) { caught = (String(e).indexOf('snap_boom') >= 0); }"
                " SceneManager.snap = origSnap;"
                " return caught ? '1' : '0';"
                "})()", throw_chk, err), err);
            TEST_CHECK_MSG(throw_chk == "1" && depth == 0 && boost_events.size() == 2u &&
                               boost_events[0] == std::make_pair(true, 'S') &&
                               boost_events[1] == std::make_pair(false, 'S'),
                           "Real-asset B12 throwing snapForBackground must release 'S' boost in finally");
            rt2.set_boost_scope_cb({});
        }

        // Also test unreferenced playing WebAudio survives shutdown without re-entrant double-free
        TEST_CHECK_MSG(rt2.eval_script(
            "(function(){ var w = new WebAudio('audio/se/Cursor1.ogg'); w.play(true, 0); })()", err), err);

        rt2.shutdown();
        std::printf("[TEST] 16-slot save roundtrip + 4 skill aliases + Pic#64..67 hub arrows + perf/stability invariants OK\n");
    }
}

void test_core_perf_stability_and_ux_units() {
    // 1. Native C++ LZString bit-exact roundtrip + vanilla lz-string.js cross-compatibility (#70 P1-10)
    {
        const std::vector<std::string> payloads = {
            "",
            "a",
            "ab",
            "abababababababa",
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
            "Hello, Winter Memories! 1234567890 ~!@#$%^&*()_+-=[]{}|;':\",./<>?",
            "\xE5\x86\xAC\xE6\x97\xA5\xE7\x8B\x82\xE6\x83\xB3\xE6\x9B\xB2\xE3\x80\x80\xE7\xBE\x8E\xE9\x9B\xAA\xE3\x83\xBB\xE7\xB5\x90\xE8\xA1\xA3\xE3\x83\xBB\xE8\x8E\x89\xE9\x9F\xB3",
            "emoji-\xF0\x9F\x98\x80-\xF0\x9F\x8E\x89-end", // 4-byte UTF-8 -> UTF-16 surrogate pairs
        };
        for (const auto& s : payloads) {
            const std::string b64 = MvPixiBridge::lz_compress_to_base64(s);
            std::string dec;
            TEST_CHECK_MSG(MvPixiBridge::lz_decompress_from_base64(b64, dec) && dec == s,
                           "Native LZString roundtrip mismatch");
        }
        // Large realistic 24 KiB JSON save payload
        std::string big_json = "{\"switches\":[null";
        for (int i = 1; i <= 2000; ++i) big_json += (i % 7 == 0) ? ",true" : ",false";
        big_json += "],\"actors\":[\"\xE5\xBC\x9F\xE5\xBC\x9F\",\"\xE7\xBE\x8E\xE9\x9B\xAA\"],\"vars\":[0";
        for (int i = 1; i <= 2000; ++i) big_json += "," + std::to_string((i * 37) % 997);
        big_json += "]}";
        const std::string big_b64 = MvPixiBridge::lz_compress_to_base64(big_json);
        TEST_CHECK(big_b64.size() < big_json.size() / 2u);
        std::string big_dec;
        TEST_CHECK(MvPixiBridge::lz_decompress_from_base64(big_b64, big_dec) && big_dec == big_json);
    }

    // 2. Failing save backend -> js_storage_set throws InternalError (#68 P1-3)
    struct FailingSaveBackend final : IMvSaveBackend {
        bool load_item(std::string_view, std::string&) const override { return false; }
        bool save_item(std::string_view, std::string_view, std::string& err) override {
            err = "simulated disk full";
            return false;
        }
        bool remove_item(std::string_view) override { return false; }
        bool has_item(std::string_view) const override { return false; }
    };

    TempDir tmp;
    write_bytes(tmp.path / "data" / "System.json",
                R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})");
    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK_MSG(vfs.mount(tmp.path.string(), err), err);

    FailingSaveBackend fail_save;
    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;
    cfg.save = &fail_save;

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    // Tracked JSMallocFunctions + js_tune_gc (#70 P0-A)
    TEST_CHECK(bridge.tracked_js_malloc_bytes() > 0u);
    std::string out;
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " __winter.tuneGc(false); __winter.tuneGc(true);"
        " var threw = false;"
        " try { localStorage.setItem('RPG File1', 'payload'); } catch (e) { threw = true; }"
        // #68 P2-3 Date.prototype.toLocaleDateString HH:MM shim (sai_Scenefile)
        " var d = new Date(2026, 0, 5, 9, 7);"
        " var dFull = d.toLocaleDateString('ja-JP', {year:'numeric',month:'2-digit',day:'2-digit',hour:'2-digit',minute:'2-digit'});"
        " var dDay = d.toLocaleDateString('ja-JP', {year:'numeric',month:'2-digit',day:'2-digit'});"
        // #68 P2-1 js_fast_step_list bad-arg refcount safety
        " var badRet = __winter.fastStepList('not-typed-array', 7, [], [], null, null, null, null);"
        // #70 P1-8 js_fast_step_list op=11 (no-op tint 234) & op=12/13 (code 111 p0==12 !pic(N)/pic(V))
        // Packed 8-int32 stride: [op, a1, a2, a3, a4, a5, a6, a7]
        " var ops = new Int32Array(["
        "   12, 0, 5, 0, 0, 2, 1, 0,"         // idx 0: !pic(5) -> false -> jump to idx 2
        "   11, 5, 20, -10, 30, 40, 0, 0,"    // idx 1: code 234 tint pic 5 to [20,-10,30,40]
        "   13, 0, 10, 1, 0, 0, 1, 0"         // idx 2: pic(vars[10]=6) -> true -> idx 3
        " ]);"
        " var vars = new Array(20); vars[10] = 6;"
        " var pics = new Array(10);"
        " pics[5] = { _tone: [20, -10, 30, 40], _toneDuration: 0 };"
        " pics[6] = { _tone: [0, 0, 0, 0], _toneDuration: 0 };"
        " var sws = [];"
        " var br = [];"
        " var r1 = __winter.fastStepList(ops, 0, 3, sws, vars, br, 0, 20, pics);"
        " var r2 = __winter.fastStepList(ops, 1, 3, sws, vars, br, 0, 20, pics);"
        " pics[5]._tone[0] = 0;"
        " var r3 = __winter.fastStepList(ops, 1, 3, sws, vars, br, 0, 20, pics);"
        // Vanilla MV 1.6.1 code 119: BOTH op=5 (legacy forward) and op=6 (jump) MUST yield -(target + 1)
        " var opsJmp = new Int32Array(["
        "   5, 0, 2, 0, 0, 0, 0, 0,"
        "   6, 0, 1, 0, 0, 0, 0, 0,"
        "   0, 0, 3, 0, 0, 0, 0, 0"
        " ]);"
        " var rJmp5 = __winter.fastStepList(opsJmp, 0, 3, sws, vars, br, 0, 20, pics);"
        " var rJmp6 = __winter.fastStepList(opsJmp, 1, 3, sws, vars, br, 0, 20, pics);"
        " return [threw, dFull === '2026/01/05 09:07', dDay === '2026/01/05', badRet === 7, r1 === 3, r2 === 3, r3 === 1, rJmp5 === -3, rJmp6 === -2]"
        "   .map(function(x){return x?'1':'0';}).join('');"
        "})()", out, err), err);
    TEST_CHECK_MSG(out == "111111111", "Core perf/stability JS unit bitmask failed: " + out);

    // 3. Synthetic query_ui_input_state checks (#71 P0-3, P1-1, P1-2, P1-4, P2-3 + #69 P1-3)
    const std::string ui_setup_js = R"JS(
      (function() {
        var sw = new Array(2000).fill(false);
        var va = new Array(2000).fill(0);
        var items = {};
        globalThis.$gameSwitches = { _data: sw, value: function(id){ return !!sw[id]; } };
        globalThis.$gameVariables = { _data: va, value: function(id){ return va[id] || 0; } };
        globalThis.$gameParty = { _items: items };
        globalThis.$gameMessage = {
          _texts: ['ambient hint'], _choices: [], _numInputVariableId: 0, _itemChoiceVariableId: 0,
          _permissionClose: false, _canMovePlayer: false, _lastText: false
        };
        globalThis.$gameMessageEx = { _data: [globalThis.$gameMessage] };
        globalThis.$gameSystem = {
          _visibleMapHpGauges: new Array(20).fill(false)
        };
        var pccCid = [];
        pccCid[15] = [0, 100]; // click CE 100
        globalThis.$gameScreen = {
          _pictureCidArray: pccCid,
          _pictureDidArray: [],
          _pictureSidArray: [],
          realPictureId: function(id) { return id; }
        };
        function makePic(id, x, y, w, h, opacity, worldAlpha, url) {
          return {
            _pictureId: id, visible: true, opacity: opacity, worldAlpha: worldAlpha,
            _bitmap: { _url: url || '', width: w, height: h },
            texture: { frame: { x: 0, y: 0, width: w, height: h } },
            worldTransform: { a: 1, b: 0, c: 0, d: 1, tx: x, ty: y },
            anchor: { x: 0, y: 0 },
            isBitmapReady: function(){ return true; }
          };
        }
        var pic15 = makePic(15, 100, 100, 60, 40, 1, 1 / 255, 'img/pictures/pcc_low_alpha.png');
        var pic16 = makePic(16, 200, 100, 60, 40, 1, 1 / 255, 'img/pictures/non_pcc_low_alpha.png');
        var pic10 = makePic(10, 650, 120, 40, 40, 255, 1.0, 'img/pictures/skill_slot_1.png');
        var pic11 = makePic(11, 650, 170, 40, 40, 255, 1.0, 'img/pictures/skill_slot_2.png');
        var pcont = { children: [pic15, pic16, pic10, pic11] };

        // Parallel event (trigger === 4) with ctype == 8 (Has Item #27) guarding Else hotspot (50..90, 50..90)
        var evHasItem = {
          _erased: false,
          _trigger: 4,
          _pageIndex: 0,
          event: function() { return { pages: [this.page()] }; },
          page: function() {
            return {
              trigger: 4,
              list: [
                { code: 111, indent: 0, parameters: [8, 27] },
                { code: 411, indent: 0, parameters: [] },
                { code: 111, indent: 1, parameters: [1, 39, 0, 50, 1] },
                { code: 111, indent: 2, parameters: [1, 39, 0, 90, 2] },
                { code: 111, indent: 3, parameters: [1, 40, 0, 50, 1] },
                { code: 111, indent: 4, parameters: [1, 40, 0, 90, 2] },
                { code: 111, indent: 5, parameters: [12, 'TouchInput.isTriggered()'] },
                { code: 412, indent: 5, parameters: [] },
                { code: 412, indent: 4, parameters: [] },
                { code: 412, indent: 3, parameters: [] },
                { code: 412, indent: 2, parameters: [] },
                { code: 412, indent: 1, parameters: [] },
                { code: 412, indent: 0, parameters: [] },
                { code: 0, indent: 0, parameters: [] }
              ]
            };
          }
        };
        globalThis.$gameMap = {
          _mapId: 10,
          _events: [null, evHasItem],
          _interpreter: { _list: null },
          isEventRunning: function() { return false; }
        };
        globalThis.SceneManager = {
          _scene: {
            constructor: { name: 'Scene_Map' },
            _messageWindow: { visible: true, openness: 255, _opening: false, _textState: null, _pauseSignToTail: false },
            _messageExWindows: [],
            _mapHpGaugeWindow: { visible: true, openness: 255, _gaugeVisible: new Array(20).fill(false) },
            _spriteset: { _pictureContainer: pcont }
          }
        };
      })();
    )JS";
    TEST_CHECK_MSG(bridge.eval_code(ui_setup_js, "<ui_state_unit>", err), err);

    // (a) Sw[7]=ON + Sw[1817]=ON + EMW prohibitClose + CE0118 skill slots + ctype==8 Else hotspot
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameSwitches._data[7] = true; $gameSwitches._data[1817] = true; $gameSwitches._data[1] = true;"
        "$gameVariables._data[276] = 12; $gameVariables._data[277] = 0;" // slot 10 occupied, slot 11 empty
        "$gameSystem._visibleMapHpGauges[19] = true; SceneManager._scene._mapHpGaugeWindow._gaugeVisible[19] = true;"
        "globalThis.__winterHotspotGen = (globalThis.__winterHotspotGen || 0) + 1;",
        "<ui_case_a>", err), err);
    MvUiInputState ui{};
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.has_blocking_message_window, "Sw[7]+prohibitClose ambient hint must NOT block (#71 P0-3)");
    TEST_CHECK_MSG(ui.is_parallel_selector_active, "Map010 Sw[1817] must set is_parallel_selector_active");
    TEST_CHECK_MSG(ui.has_top_hp_gauge, "TMMapHpGauge gaugeT must set has_top_hp_gauge (#69 P1-3)");
    bool has_ce0118_10 = false, has_ce0118_11 = false, has_ctype8_hotspot = false;
    for (const auto& t : ui.targets) {
        if (t.id == -10) has_ce0118_10 = true;
        if (t.id == -11) has_ce0118_11 = true;
        if (t.id <= -100) has_ctype8_hotspot = true;
    }
    TEST_CHECK_MSG(has_ce0118_10 && !has_ce0118_11, "CE0118 must export occupied Pic #10 (-10) and skip empty #11 (#71 P1-2)");
    TEST_CHECK_MSG(has_ctype8_hotspot, "Section 5 parallel ctype==8 Else hotspot must export even when Sw[7]=ON (#71 P0-3/P2-3)");

    // (a2) With Sw[7]=OFF, opacity==1 PCC pic #15 MUST export while non-PCC pic #16 MUST NOT (#71 P1-1)
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[7] = false;", "<ui_case_a2>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.can_switch_skill_tab, "CE0120 14-switch guard must allow tab switch when Sw[1]=ON and all 13 blockers OFF (#81)");
    bool has_pcc15 = false, has_nonpcc16 = false;
    for (const auto& t : ui.targets) {
        if (t.id == 15) has_pcc15 = true;
        if (t.id == 16) has_nonpcc16 = true;
    }
    TEST_CHECK_MSG(has_pcc15 && !has_nonpcc16, "opacity==1 PCC must export while non-PCC must not (#71 P1-1)");

    // (a3) #81 CE0120 14-switch can_switch_skill_tab blockers + Sw[25] & Var[116..120]==1 skill slot guards
    {
        for (int blk_sw : {240, 78, 1635, 6, 255, 60, 42, 39, 25, 359, 86, 3, 1700}) {
            TEST_CHECK_MSG(bridge.eval_code(
                "$gameSwitches._data[" + std::to_string(blk_sw) + "] = true;", "<ui_ce120_blk>", err), err);
            MvUiInputState st{};
            bridge.query_ui_input_state(st);
            TEST_CHECK_MSG(!st.can_switch_skill_tab, "CE0120 blocker switch failed to clear can_switch_skill_tab");
            if (blk_sw == 25) {
                for (const auto& t : st.targets) {
                    TEST_CHECK_MSG(t.id != -10, "Sw[25] (skill following) must suppress CE0118 slot -10 (#81)");
                }
            }
            TEST_CHECK_MSG(bridge.eval_code(
                "$gameSwitches._data[" + std::to_string(blk_sw) + "] = false;", "<ui_ce120_clr>", err), err);
        }
        // Locked/greyed slot (Var[116] == 1) must suppress Pic #10 (-10) while Var[116] == 0 exports it
        TEST_CHECK_MSG(bridge.eval_code("$gameVariables._data[116] = 1;", "<ui_var116_lock>", err), err);
        MvUiInputState st_lock{};
        bridge.query_ui_input_state(st_lock);
        TEST_CHECK(st_lock.can_switch_skill_tab);
        for (const auto& t : st_lock.targets) {
            TEST_CHECK_MSG(t.id != -10, "Var[116]==1 locked skill slot must not export -10 (#81)");
        }
        TEST_CHECK_MSG(bridge.eval_code("$gameVariables._data[116] = 0;", "<ui_var116_ok>", err), err);
        MvUiInputState st_ok{};
        bridge.query_ui_input_state(st_ok);
        bool saw10 = false;
        for (const auto& t : st_ok.targets) {
            if (t.id == -10) saw10 = true;
        }
        TEST_CHECK_MSG(saw10, "Restoring Var[116]=0 must re-export occupied skill slot -10 (#81)");
    }

    // (b) Gain Item #27 -> ctype==8 becomes true -> Else hotspot disappears; Sw[3]=ON -> CE0118 suppressed; gaugeT off
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameParty._items[27] = 1; $gameSwitches._data[3] = true;"
        "$gameSystem._visibleMapHpGauges[19] = false; SceneManager._scene._mapHpGaugeWindow._gaugeVisible[19] = false;"
        "globalThis.__winterHotspotGen = (globalThis.__winterHotspotGen || 0) + 1;",
        "<ui_case_b>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK(!ui.has_top_hp_gauge);
    for (const auto& t : ui.targets) {
        TEST_CHECK_MSG(t.id != -10, "CE0118 slot must be suppressed when Sw[3]=ON");
        TEST_CHECK_MSG(t.id > -100, "ctype==8 Else ghost hotspot must vanish once Item #27 is owned (#71 P2-3)");
    }

    // (c) Mode gating (#71 P1-4): Map134 != DiaryScreen, Map004/146 require Sw[279]/[966], Map009/053 require Sw[613]/[1116]
    auto check_mode = [&](const char* js_set, MvGameplayMode expect) {
        TEST_CHECK_MSG(bridge.eval_code(js_set, "<ui_mode>", err), err);
        MvUiInputState st{};
        bridge.query_ui_input_state(st);
        TEST_CHECK(st.gameplay_mode == expect);
    };
    check_mode("$gameSwitches._data[3]=false; $gameMap._mapId=134;", MvGameplayMode::NormalHub);
    check_mode("$gameMap._mapId=4; $gameSwitches._data[279]=false;", MvGameplayMode::NormalHub);
    check_mode("$gameMap._mapId=4; $gameSwitches._data[279]=true;", MvGameplayMode::DiaryScreen);
    check_mode("$gameSwitches._data[279]=false; $gameMap._mapId=146; $gameSwitches._data[966]=false;", MvGameplayMode::NormalHub);
    check_mode("$gameMap._mapId=146; $gameSwitches._data[966]=true;", MvGameplayMode::DiaryScreen);
    check_mode("$gameSwitches._data[966]=false; $gameMap._mapId=9; $gameSwitches._data[613]=false;", MvGameplayMode::NormalHub);
    check_mode("$gameMap._mapId=9; $gameSwitches._data[613]=true;", MvGameplayMode::CharacterSelect);
    check_mode("$gameSwitches._data[613]=false; $gameMap._mapId=53; $gameSwitches._data[1116]=false;", MvGameplayMode::NormalHub);
    check_mode("$gameMap._mapId=53; $gameSwitches._data[1116]=true;", MvGameplayMode::CharacterSelect);

    // (d) Live H-Scene EV013 speed-tier swap (`Sw[41] && !Sw[42] && !Sw[60] && !Sw[78] && !Sw[116]`)
    //     with a finished EMW 終了禁止 hint bubble (`_permissionClose=false, _lastText=true`) must keep
    //     `has_blocking_message_window == false` so ZR is never dropped mid-tier-swap (preventing
    //     CE0128's vanilla Var[180]==283..284 infinite oscillation), while active dialogue or cutscenes still block.
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameSwitches._data[1116]=false; $gameMap._mapId=26;"
        "$gameMap.isEventRunning = function(){ return true; };"
        "$gameSwitches._data[41]=true; $gameSwitches._data[42]=false; $gameSwitches._data[60]=false;"
        "$gameSwitches._data[78]=false; $gameSwitches._data[116]=false;"
        "$gameMessage._permissionClose = false;"
        "$gameMessage._lastText = true;"
        "SceneManager._scene._messageWindow.openness = 255;",
        "<ui_ev013_swap>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK(ui.gameplay_mode == MvGameplayMode::HSceneGauge);
    TEST_CHECK_MSG(!ui.has_blocking_message_window,
                   "Finished EMW prohibitClose during EV013 speed-tier swap must not drop ZR");
    // Cutscene Sw[42]=ON must still block even when finished
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[42]=true;", "<ui_ev013_cutscene>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.has_blocking_message_window,
                   "H-Scene cutscene (Sw[42]=ON) with running event & open EMW must still block");
    // Active un-finished text (`_lastText=false`) must still block even when Sw[116]=OFF
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameSwitches._data[42]=false; $gameMessage._lastText = false;",
        "<ui_ev013_busy>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.has_blocking_message_window,
                   "Unfinished EMW message (_lastText=false) must still block");

    // (e) is_call_heroine_placement reflects (map_id == 10 && Sw[1636])
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameMap.isEventRunning = function(){ return false; };"
        "$gameMessage._texts = []; $gameMessage._permissionClose = true; $gameMessage._lastText = false;"
        "SceneManager._scene._messageWindow.openness = 0;"
        "$gameSwitches._data[41]=false; $gameSwitches._data[78]=false; $gameSwitches._data[1636]=true;"
        "$gameMap._mapId = 10;",
        "<ui_call_heroine_on>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_call_heroine_placement, "Map010 + Sw[1636]=ON must set is_call_heroine_placement");
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[1636]=false;", "<ui_call_heroine_off>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_call_heroine_placement, "Map010 + Sw[1636]=OFF must clear is_call_heroine_placement");
    TEST_CHECK_MSG(bridge.eval_code("$gameMap._mapId = 25; $gameSwitches._data[1636]=true;", "<ui_call_heroine_m25>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_call_heroine_placement, "Non-Map010 with Sw[1636]=ON must NOT set is_call_heroine_placement");

    // (f) Section 5 SetSpotVar excludes Var[282] current spot dynamically across cache hits,
    //     while keeping all other spots and NEVER filtering Sw[1636].
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        var evSpots = {
          _erased: false,
          _trigger: 4,
          _pageIndex: 0,
          event: function() { return { pages: [this.page()] }; },
          page: function() {
            return {
              trigger: 4,
              list: [
                { code: 111, indent: 0, parameters: [1, 41, 0, 12, 0] },
                  // Spot 43: [415..490, 238..300]
                  { code: 111, indent: 1, parameters: [1, 39, 0, 415, 1] },
                    { code: 111, indent: 2, parameters: [1, 39, 0, 490, 2] },
                      { code: 111, indent: 3, parameters: [1, 40, 0, 238, 1] },
                        { code: 111, indent: 4, parameters: [1, 40, 0, 300, 2] },
                          { code: 122, indent: 5, parameters: [42, 42, 0, 0, 43] },
                        { code: 412, indent: 4, parameters: [] },
                      { code: 412, indent: 3, parameters: [] },
                    { code: 412, indent: 2, parameters: [] },
                  { code: 412, indent: 1, parameters: [] },
                  // Spot 44: [336..435, 276..347]
                  { code: 111, indent: 1, parameters: [1, 39, 0, 336, 1] },
                    { code: 111, indent: 2, parameters: [1, 39, 0, 435, 2] },
                      { code: 111, indent: 3, parameters: [1, 40, 0, 276, 1] },
                        { code: 111, indent: 4, parameters: [1, 40, 0, 347, 2] },
                          { code: 122, indent: 5, parameters: [42, 42, 0, 0, 44] },
                        { code: 412, indent: 4, parameters: [] },
                      { code: 412, indent: 3, parameters: [] },
                    { code: 412, indent: 2, parameters: [] },
                  { code: 412, indent: 1, parameters: [] },
                  // Spot 45: [100..180, 120..200]
                  { code: 111, indent: 1, parameters: [1, 39, 0, 100, 1] },
                    { code: 111, indent: 2, parameters: [1, 39, 0, 180, 2] },
                      { code: 111, indent: 3, parameters: [1, 40, 0, 120, 1] },
                        { code: 111, indent: 4, parameters: [1, 40, 0, 200, 2] },
                          { code: 122, indent: 5, parameters: [42, 42, 0, 0, 45] },
                        { code: 412, indent: 4, parameters: [] },
                      { code: 412, indent: 3, parameters: [] },
                    { code: 412, indent: 2, parameters: [] },
                  { code: 412, indent: 1, parameters: [] },
                { code: 412, indent: 0, parameters: [] },
                { code: 0, indent: 0, parameters: [] }
              ]
            };
          }
        };
        $gameMap._mapId = 26;
        $gameMap._events = [null, evSpots];
        $gameVariables._data[41] = 12;
        $gameVariables._data[282] = 43;
        $gameSwitches._data[41] = true;
        $gameSwitches._data[78] = true;
        $gameSwitches._data[1636] = false;
        globalThis.__winterHotspotGen = 777;
      })();
    )JS", "<ui_sec5_spots>", err), err);
    auto collect_sec5_xs = [](const MvUiInputState& st) {
        std::vector<int> xs;
        for (const auto& t : st.targets) {
            if (t.id <= -100) xs.push_back(static_cast<int>(t.rect.x + 0.5f));
        }
        return xs;
    };
    bridge.query_ui_input_state(ui);
    {
        const auto xs = collect_sec5_xs(ui);
        TEST_CHECK_MSG(xs.size() == 2u && xs[0] == 336 && xs[1] == 100,
                       "Sw[78] with Var[282]=43 must exclude spot 43 (x=415) and keep spots 44 & 45");
    }
    // Change Var[282] to 44 WITHOUT bumping __winterHotspotGen (exercises sec5_cached_raw_targets_ hit!)
    TEST_CHECK_MSG(bridge.eval_code("$gameVariables._data[282] = 44;", "<ui_sec5_var282_44>", err), err);
    bridge.query_ui_input_state(ui);
    {
        const auto xs = collect_sec5_xs(ui);
        TEST_CHECK_MSG(xs.size() == 2u && xs[0] == 415 && xs[1] == 100,
                       "Changing Var[282]=44 on cached sec5 must dynamically exclude spot 44 (x=336) and restore 43");
    }
    // Sw[1636] (Call Heroine on Map010) must NEVER filter Var[282]
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameMap._mapId = 10; $gameSwitches._data[41] = false; $gameSwitches._data[78] = false;"
        "$gameSwitches._data[1636] = true; $gameVariables._data[282] = 44;"
        "globalThis.__winterHotspotGen = 778;",
        "<ui_sec5_sw1636>", err), err);
    bridge.query_ui_input_state(ui);
    {
        const auto xs = collect_sec5_xs(ui);
        TEST_CHECK_MSG(ui.is_call_heroine_placement && xs.size() == 3u &&
                           xs[0] == 415 && xs[1] == 336 && xs[2] == 100,
                       "Sw[1636] must NOT filter Var[282] and must keep all 3 placement spots");
    }

    // (g) Active H-scene couple merging (Pic #31..33 + Pic #34 -> 1 target with opaque click fallback,
    //     preserving non-active heroines separately).
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        function makeCanvasPic(id, x, y, w, h, drawFn) {
          var cv = document.createElement('canvas');
          cv.width = w;
          cv.height = h;
          var c2d = cv.getContext('2d');
          drawFn(c2d);
          return {
            _pictureId: id, visible: true, opacity: 255, worldAlpha: 1.0,
            _bitmap: { _url: 'img/pictures/h_' + id + '.png', width: w, height: h },
            texture: {
              frame: { x: 0, y: 0, width: w, height: h },
              baseTexture: { source: cv }
            },
            worldTransform: { a: 1, b: 0, c: 0, d: 1, tx: x, ty: y },
            anchor: { x: 0, y: 0 },
            isBitmapReady: function(){ return true; }
          };
        }
        // Pic #31 (active heroine): hollow center at (50,50); opaque corners [10..30,10..30] & [70..90,70..90]
        var p31 = makeCanvasPic(31, 100, 100, 100, 100, function(ctx) {
          ctx.fillStyle = '#ff0000';
          ctx.fillRect(10, 10, 20, 20);
          ctx.fillRect(70, 70, 20, 20);
        });
        // Pic #34 (protagonist): placed at x=240 so union center (x=215, y=150) falls in transparent gap!
        var p34 = makeCanvasPic(34, 240, 100, 100, 100, function(ctx) {
          ctx.fillStyle = '#00ff00';
          ctx.fillRect(20, 20, 60, 60);
        });
        // Pic #32 (non-active 2nd heroine): must remain untouched as a separate target!
        var p32 = makeCanvasPic(32, 450, 100, 80, 80, function(ctx) {
          ctx.fillStyle = '#0000ff';
          ctx.fillRect(10, 10, 60, 60);
        });
        $gameScreen._pictureCidArray = [];
        $gameScreen._pictureCidArray[31] = [0, 163];
        $gameScreen._pictureCidArray[32] = [0, 164];
        $gameScreen._pictureCidArray[34] = [0, 163];
        SceneManager._scene._spriteset._pictureContainer.children = [p31, p34, p32];
        globalThis.__testP31 = p31;
        globalThis.__testP32 = p32;
        globalThis.__testP34 = p34;
        $gameMap._mapId = 26;
        $gameSwitches._data[7] = false;
        $gameSwitches._data[41] = true;
        $gameSwitches._data[78] = false;
        $gameSwitches._data[1636] = false;
        $gameVariables._data[262] = 1; // slot #31 = heroine 1
        $gameVariables._data[263] = 2; // slot #32 = heroine 2
        $gameVariables._data[264] = 0;
        $gameVariables._data[281] = 1; // active H heroine = 1 -> Pic #31
      })();
    )JS", "<ui_couple_merge_setup>", err), err);

    bridge.query_ui_input_state(ui);
    {
        TEST_CHECK_MSG(ui.gameplay_mode == MvGameplayMode::HSceneGauge, "Expected HSceneGauge mode");
        TEST_CHECK_MSG(ui.active_couple_target_id == 31, "Expected merged active_couple_target_id == 31");
        const MvInteractiveTarget* t31 = nullptr;
        const MvInteractiveTarget* t32 = nullptr;
        const MvInteractiveTarget* t34 = nullptr;
        for (const auto& t : ui.targets) {
            if (t.id == 31) t31 = &t;
            if (t.id == 32) t32 = &t;
            if (t.id == 34) t34 = &t;
        }
        TEST_CHECK_MSG(t31 != nullptr && t34 == nullptr, "Pic #34 must merge into Pic #31 and be removed");
        TEST_CHECK_MSG(t32 != nullptr, "Non-active heroine Pic #32 must remain a separate target");
        // Union of [110..190, 110..190] and [260..320, 120..180] = [110..320, 110..190]
        TEST_CHECK_MSG(std::fabs(t31->rect.x - 110.0f) < 1.0f &&
                           std::fabs(t31->rect.y - 110.0f) < 1.0f &&
                           std::fabs(t31->rect.w - 210.0f) < 1.0f &&
                           std::fabs(t31->rect.h - 80.0f) < 1.0f,
                       "Merged couple rect must equal union of active heroine and Pic #34");
        TEST_CHECK_MSG(t31->has_custom_click,
                       "Union center in transparent gap + hollow Pic #31 center must pick custom opaque click");
        // Verify chosen click point is strictly inside one of Pic #31's opaque corner blocks:
        // [110..130, 110..130) or [170..190, 170..190)
        const float hx = t31->hit_x();
        const float hy = t31->hit_y();
        const bool in_tl = (hx >= 110.0f && hx < 130.0f && hy >= 110.0f && hy < 130.0f);
        const bool in_br = (hx >= 170.0f && hx < 190.0f && hy >= 170.0f && hy < 190.0f);
        TEST_CHECK_MSG(in_tl || in_br, "Custom click point must land on verified opaque pixel of Pic #31");
    }

    // Move Pic #34 right onto the union center so center itself is opaque -> has_custom_click == false
    TEST_CHECK_MSG(bridge.eval_code("__testP34.worldTransform.tx = 110;", "<ui_couple_opaque_center>", err), err);
    bridge.query_ui_input_state(ui);
    {
        TEST_CHECK_MSG(ui.active_couple_target_id == 31, "Merged active_couple_target_id must stay 31");
        const MvInteractiveTarget* t31 = nullptr;
        const MvInteractiveTarget* t34 = nullptr;
        for (const auto& t : ui.targets) {
            if (t.id == 31) t31 = &t;
            if (t.id == 34) t34 = &t;
        }
        TEST_CHECK_MSG(t31 != nullptr && t34 == nullptr, "Pic #34 must remain merged into Pic #31");
        TEST_CHECK_MSG(!t31->has_custom_click,
                       "When union center is already opaque, has_custom_click should remain false");
    }

    // Only Pic #34 visible (hide Pic #31) with hollow center on #34 -> active_couple_target_id == 34 + opaque click
    TEST_CHECK_MSG(bridge.eval_code(
        "__testP31.visible = false;"
        "__testP34.texture.baseTexture.source.getContext('2d').clearRect(35, 35, 30, 30);",
        "<ui_couple_single_p34>", err), err);
    bridge.query_ui_input_state(ui);
    {
        TEST_CHECK_MSG(ui.active_couple_target_id == 34, "Single visible Pic #34 must set active_couple_target_id == 34");
        const MvInteractiveTarget* t34 = nullptr;
        for (const auto& t : ui.targets) {
            if (t.id == 34) t34 = &t;
        }
        TEST_CHECK_MSG(t34 != nullptr && t34->has_custom_click,
                       "Single Pic #34 with transparent center must compute custom opaque click");
        const float hx = t34->hit_x();
        const float hy = t34->hit_y();
        // #34 is at tx=110, ty=100; opaque ring is [20..80, 20..80] minus hole [35..65, 35..65]
        const float px = hx - 110.0f;
        const float py = hy - 100.0f;
        const bool in_ring = (px >= 20.0f && px < 80.0f && py >= 20.0f && py < 80.0f) &&
                             !(px >= 35.0f && px < 65.0f && py >= 35.0f && py < 65.0f);
        TEST_CHECK_MSG(in_ring, "Single Pic #34 custom click must land on opaque ring pixel");
    }

    // During Sw[78]=ON (is_position_swap), active couple merge must NOT run
    TEST_CHECK_MSG(bridge.eval_code("__testP31.visible = true; $gameSwitches._data[78] = true;",
                                    "<ui_couple_swap_off>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.active_couple_target_id == 0,
                   "active_couple_target_id must be 0 when is_position_swap (Sw[78]) is active");

    // (g2) Map026 stale Var[262]==3 + active Var[263]==3 with only Pic #32 & Pic #34 visible:
    //      must prioritize visible Pic #32 and merge Pic #32 + Pic #34 cleanly (Pic #34 removed)!
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameMap._mapId = 26;"
        "$gameSwitches._data[41] = true; $gameSwitches._data[78] = false;"
        "$gameVariables._data[281] = 3;"
        "$gameVariables._data[262] = 3;" // stale slot #31 left over from Map010
        "$gameVariables._data[263] = 3;" // active Map026 slot #32
        "$gameVariables._data[264] = 0;"
        "__testP31.visible = false;"
        "__testP32.visible = true;"
        "__testP34.visible = true;"
        "__testP34.worldTransform.tx = 420;"
        "$gameScreen._pictureCidArray[32] = [0, 163];"
        "$gameScreen._pictureCidArray[34] = [0, 163];",
        "<ui_couple_map026_stale_v262>", err), err);
    bridge.query_ui_input_state(ui);
    {
        TEST_CHECK_MSG(ui.gameplay_mode == MvGameplayMode::HSceneGauge,
                       "Expected HSceneGauge mode for Map026 stale Var[262] test");
        TEST_CHECK_MSG(ui.active_couple_target_id == 32,
                       "Visible Pic #32 (Var[263]==3) must win over invisible stale Var[262]==3");
        const MvInteractiveTarget* t31 = nullptr;
        const MvInteractiveTarget* t32 = nullptr;
        const MvInteractiveTarget* t34 = nullptr;
        for (const auto& t : ui.targets) {
            if (t.id == 31) t31 = &t;
            if (t.id == 32) t32 = &t;
            if (t.id == 34) t34 = &t;
        }
        TEST_CHECK_MSG(t31 == nullptr, "Hidden Pic #31 must not be exported");
        TEST_CHECK_MSG(t32 != nullptr && t34 == nullptr,
                       "Pic #34 must merge into visible active Pic #32 and be removed");
        // Pic #32 opaque bounds: tx=450, ty=100, fill [10..70,10..70] -> [460..520, 110..170]
        // Pic #34 opaque bounds: tx=420, ty=100, fill [20..80,20..80] -> [440..500, 120..180]
        // Union: [440..520, 110..180] (w=80, h=70)
        TEST_CHECK_MSG(std::fabs(t32->rect.x - 440.0f) < 1.0f &&
                           std::fabs(t32->rect.y - 110.0f) < 1.0f &&
                           std::fabs(t32->rect.w - 80.0f) < 1.0f &&
                           std::fabs(t32->rect.h - 70.0f) < 1.0f,
                       "Merged Pic #32+#34 rect must equal exact union");
    }

    // (h) Read-only `is_loading_transition` accuracy across Scene_Boot, _nextScene,
    //     $gamePlayer._transferring, $dataMap == null/undefined, and steady Scene_Map / menus.
    {
        auto check_loading = [&](const char* js_set, bool expect_loading, const char* label) {
            TEST_CHECK_MSG(bridge.eval_code(js_set, "<ui_loading>", err), err);
            MvUiInputState st{};
            bridge.query_ui_input_state(st);
            TEST_CHECK_MSG(st.is_loading_transition == expect_loading, label);
        };
        check_loading(
            "SceneManager._scene = { constructor: { name: 'Scene_Map' }, _messageWindow: { visible: false, openness: 0 }, _messageExWindows: [], _spriteset: { _pictureContainer: { children: [] } } };"
            "SceneManager._nextScene = null;"
            "globalThis.$dataMap = { width: 17, height: 13 };"
            "globalThis.$gamePlayer = { _transferring: false };",
            false, "Steady Scene_Map with loaded $dataMap and !_transferring must be false");
        check_loading(
            "SceneManager._scene = { constructor: { name: 'Scene_Menu' } };"
            "SceneManager._nextScene = null;"
            "globalThis.$dataMap = null;",
            false, "Steady non-map Scene_Menu with _nextScene==null must be false");
        check_loading(
            "SceneManager._scene = { constructor: { name: 'Scene_Boot' } };"
            "SceneManager._nextScene = null;",
            true, "Scene_Boot must set is_loading_transition == true");
        check_loading(
            "SceneManager._scene = { constructor: { name: '' } };"
            "SceneManager._nextScene = null;",
            true, "Empty scene name must set is_loading_transition == true");
        check_loading(
            "SceneManager._scene = null;"
            "SceneManager._nextScene = null;",
            true, "Null SceneManager._scene must set is_loading_transition == true");
        check_loading(
            "SceneManager._scene = { constructor: { name: 'Scene_Map' }, _messageWindow: { visible: false, openness: 0 }, _messageExWindows: [], _spriteset: { _pictureContainer: { children: [] } } };"
            "SceneManager._nextScene = { constructor: { name: 'Scene_Menu' } };"
            "globalThis.$dataMap = { width: 17, height: 13 };"
            "globalThis.$gamePlayer = { _transferring: false };",
            true, "Non-null SceneManager._nextScene must set is_loading_transition == true");
        check_loading(
            "SceneManager._nextScene = null;"
            "globalThis.$dataMap = null;",
            true, "Scene_Map with $dataMap == null must set is_loading_transition == true");
        check_loading(
            "globalThis.$dataMap = undefined;",
            true, "Scene_Map with $dataMap == undefined must set is_loading_transition == true");
        check_loading(
            "globalThis.$dataMap = { width: 17, height: 13 };"
            "globalThis.$gamePlayer._transferring = true;",
            true, "Scene_Map with $gamePlayer._transferring == true must set is_loading_transition == true");
        check_loading(
            "globalThis.$gamePlayer._transferring = false;",
            false, "Clearing $gamePlayer._transferring on steady Scene_Map must return to false");
    }

    bridge.shutdown();
    std::printf("[TEST] Core perf/stability/UX units (LZString, GC, storage throw, toLocaleDateString, fastStepList, UI gating, SetSpotVar, H-couple merge, loading transition) OK\n");
}

void test_hover_trigger11_and_emw_ambient_unit() {
    TempDir tmp;
    write_bytes(tmp.path / "data" / "System.json",
                R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})");
    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK_MSG(vfs.mount(tmp.path.string(), err), err);

    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    // Build minimal MV prototypes so real `install_mv_post_hooks()` installs the exact production
    // `Sprite_Picture.prototype.callTouch`, `Scene_Base.prototype.updateTouchPictures`,
    // `Game_Map.prototype.setupPictureCommonEvent`, and `Game_Interpreter` hooks!
    const char* setup_js = R"JS(
      (function() {
        globalThis.__winterPluginsLoaded = true;
        globalThis.Utils = {};
        globalThis.Decrypter = {};
        globalThis.Sprite = function Sprite() {};
        globalThis.WindowLayer = function WindowLayer() {};
        WindowLayer.prototype.initialize = function() {};
        globalThis.Bitmap = function Bitmap() {};
        globalThis.WebAudio = function WebAudio() {};
        globalThis.AudioManager = {};
        globalThis.Graphics = { frameCount: 1 };
        globalThis.TouchInput = { isReleased: function() { return false; } };
        globalThis.Scene_Battle = function Scene_Battle() {};
        globalThis.Scene_Base = function Scene_Base() {};
        Scene_Base.prototype.updateTouchPictures = function() {};
        globalThis.Game_Message = function Game_Message() {};
        Game_Message.prototype.add = function() {};
        globalThis.Game_Interpreter = function Game_Interpreter() { this.clear(); };
        Game_Interpreter.prototype.clear = function() {
          this._mapId = 0; this._eventId = 0; this._list = null;
          this._index = 0; this._waitCount = 0; this._waitMode = '';
          this._branch = {}; this._childInterpreter = null;
          this._frameCount = 0; this._freezeChecker = 0;
        };
        Game_Interpreter.prototype.setup = function(list, eventId) {
          this.clear(); this._list = list; this._eventId = eventId || 0;
        };
        Game_Interpreter.prototype.setupFromPicture = function(list) {
          this.setup(list, null);
        };
        Game_Interpreter.prototype.isRunning = function() { return !!this._list; };
        Game_Interpreter.prototype.terminate = function() { this._list = null; };
        Game_Interpreter.prototype.updateChild = function() { return false; };
        Game_Interpreter.prototype.updateWaitMode = function() { return false; };
        Game_Interpreter.prototype.jumpTo = function(index) { this._index = index; };
        Game_Interpreter.prototype.executeCommand = function() {
          var cmd = this._list && this._list[this._index];
          if (!cmd) { this.terminate(); return false; }
          this._index++;
          return true;
        };
        Game_Interpreter.prototype.update = function() {};

        globalThis.Game_Map = function Game_Map() {
          this._mapId = 26;
          this._interpreter = new Game_Interpreter();
          this._events = [];
        };
        Game_Map.prototype.isEventRunning = function() { return this._interpreter.isRunning(); };
        Game_Map.prototype.isAnyEventStarting = function() { return false; };
        Game_Map.prototype.setupPictureCommonEvent = function() {
          var commonId = $gameTemp.pictureCommonId();
          var ev = $dataCommonEvents[commonId];
          var ok = false;
          if (commonId > 0 && !this.isEventRunning() && ev) {
            this._interpreter.setupFromPicture(ev.list);
            ok = true;
          }
          $gameTemp.clearPictureCallInfo();
          return ok;
        };

        globalThis.Sprite_Picture = function Sprite_Picture(pid) {
          this._pictureId = pid;
          this.visible = true;
          this._onMouse = false;
          this._outMouse = false;
          this._transparent = false;
          this._firedTriggers = [];
          this._triggerHandler = [];
        };
        Sprite_Picture.prototype.isTouchable = function() { return true; };
        Sprite_Picture.prototype.isTransparent = function() { return !!this._transparent; };
        Sprite_Picture.prototype.callTouch = function() {};
        Sprite_Picture.prototype.fireTouchEvent = function(commandIds, i) {
          this._firedTriggers.push(i);
          $gameTemp.onTouchPicture(commandIds[i], this._pictureId);
        };

        globalThis.$gameSwitches = { _data: new Array(2000).fill(false), value: function(id){ return !!this._data[id]; }, setValue: function(id, v){ this._data[id] = !!v; } };
        globalThis.$gameVariables = { _data: new Array(2000).fill(0), value: function(id){ return this._data[id] || 0; }, setValue: function(id, v){ this._data[id] = v; } };
        globalThis.$dataSystem = { switches: new Array(2000), variables: new Array(2000) };
        globalThis.$gameSystem = {};
        globalThis.$dataMap = { width: 17, height: 13 };
        globalThis.$gamePlayer = { _transferring: false };
        globalThis.$gameTemp = {
          _pictureCommonId: 0,
          _touchPictureId: 0,
          pictureCommonId: function() { return this._pictureCommonId; },
          clearPictureCallInfo: function() { this._pictureCommonId = 0; this._touchPictureId = 0; },
          onTouchPicture: function(cid, pid) {
            if ($gameMap.isEventRunning()) return;
            this._pictureCommonId = cid;
            this._touchPictureId = pid;
          }
        };
        globalThis.$gameScreen = {
          _pictures: [],
          _pictureCidArray: [],
          _pictureDidArray: [],
          realPictureId: function(id) { return id; },
          getPictureCid: function(id) { return this._pictureCidArray[id] || null; }
        };
        globalThis.$gameMap = new Game_Map();
        // CE0163 (click) & CE0164 (hover trigger 11) both contain a code 119 1-frame yield!
        globalThis.$dataCommonEvents = [];
        globalThis.$dataCommonEvents[163] = {
          id: 163,
          list: [
            { code: 122, indent: 0, parameters: [910, 910, 0, 0, 1] },
            { code: 119, indent: 0, parameters: ['SKIP_CLICK'] },
            { code: 118, indent: 0, parameters: ['SKIP_CLICK'] },
            { code: 122, indent: 0, parameters: [910, 910, 0, 0, 2] },
            { code: 0, indent: 0, parameters: [] }
          ]
        };
        globalThis.$dataCommonEvents[164] = {
          id: 164,
          list: [
            { code: 122, indent: 0, parameters: [911, 911, 0, 0, 1] },
            { code: 119, indent: 0, parameters: ['SKIP_HOVER'] },
            { code: 118, indent: 0, parameters: ['SKIP_HOVER'] },
            { code: 122, indent: 0, parameters: [911, 911, 0, 0, 2] },
            { code: 0, indent: 0, parameters: [] }
          ]
        };
        // Open Map026 EMW 6 終了禁止 bubble with _lastText=false & Sw[116]=true so ONLY hover-origin
        // suppression of is_event_running can keep it ambient!
        var emw6Msg = {
          _texts: ['EMW 6 ambient hint'], _choices: [],
          _numInputVariableId: 0, _itemChoiceVariableId: 0,
          _permissionClose: false, _canMovePlayer: false, _lastText: false
        };
        var emw6Win = { visible: true, openness: 255, _gameMessage: emw6Msg, _winterAmbientBubble: false };
        globalThis.$gameMessage = {
          _texts: [], _choices: [], _numInputVariableId: 0, _itemChoiceVariableId: 0,
          _permissionClose: true, _canMovePlayer: false, _lastText: false
        };
        globalThis.$gameSwitches._data[41] = true;
        globalThis.$gameSwitches._data[116] = true; // disable hscene_speed_swap bypass to isolate hover fix

        var sp32 = new Sprite_Picture(32);
        var sp31 = new Sprite_Picture(31);
        globalThis.__sp31 = sp31;
        globalThis.__sp32 = sp32;
        globalThis.SceneManager = {
          _nextScene: null,
          isNextScene: function() { return false; },
          _scene: {
            constructor: { name: 'Scene_Map' },
            _messageWindow: { visible: false, openness: 0, _gameMessage: $gameMessage },
            _messageExWindows: [null, null, null, null, null, null, emw6Win],
            _spriteset: { _pictureContainer: { children: [sp31, sp32] } },
            updateTouchPictures: function() { return Scene_Base.prototype.updateTouchPictures.call(this); }
          }
        };
      })();
    )JS";
    TEST_CHECK_MSG(bridge.eval_code(setup_js, "<hover11_setup>", err), err);
    TEST_CHECK_MSG(bridge.install_mv_post_hooks(err), err);

    // 1. Pass 1 click (trigger 1) beats Pass 2 trigger 11 (isMoved), setting _winterHoverPicCommonId = 0.
    //    Also verify Pass 2 order [4, 5, 11] and !isTransparent() enforcement on trigger 11 ONLY.
    std::string res;
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        var sp31 = __sp31, sp32 = __sp32;
        var c1 = []; c1[1] = 163; c1[11] = 164;
        var c2 = []; c2[4] = 165; c2[5] = 166; c2[11] = 164;
        $gameScreen._pictureCidArray[31] = c1;
        $gameScreen._pictureCidArray[32] = c2;

        // (a) Click on lower sp31 (Pass 1) MUST beat isMoved on higher sp32 (Pass 2)!
        sp31._transparent = false;
        sp31._triggerHandler = [];
        sp31._triggerHandler[1] = function() { return true; };
        sp31._triggerHandler[11] = function() { return true; };
        sp32._transparent = false;
        sp32._triggerHandler = [];
        sp32._triggerHandler[4] = function() { return false; };
        sp32._triggerHandler[5] = function() { return false; };
        sp32._triggerHandler[11] = function() { return true; };
        $gameTemp.clearPictureCallInfo();
        $gameTemp._winterHoverPicCommonId = 999;
        SceneManager._scene.updateTouchPictures();
        var pass1BeatsPass2 = ($gameTemp.pictureCommonId() === 163 && $gameTemp._winterHoverPicCommonId === 0);

        // (b) Combined callTouch(0) on sp31 with both trigger 1 & 11 true fires Pass 1 only
        $gameTemp.clearPictureCallInfo();
        $gameTemp._winterHoverPicCommonId = 999;
        var ok0 = sp31.callTouch(0);
        var mode0ClickFirst = (ok0 && $gameTemp.pictureCommonId() === 163 && $gameTemp._winterHoverPicCommonId === 0);

        // (c) Trigger 11 MUST enforce !isTransparent() (PictureCallCommon.js:816)
        $gameTemp.clearPictureCallInfo();
        $gameTemp._winterHoverPicCommonId = 0;
        sp32._transparent = true;
        var transp11Blocked = (!sp32.callTouch(2) && $gameTemp.pictureCommonId() === 0 && $gameTemp._winterHoverPicCommonId === 0);

        // (d) Trigger 5 (outFocus) STILL fires even when isTransparent() is true, and precedes 11 in [4, 5, 11]
        sp32._triggerHandler[5] = function() { return true; };
        var ok5 = sp32.callTouch(2);
        var focus5OrderOk = (ok5 && $gameTemp.pictureCommonId() === 166 && $gameTemp._winterHoverPicCommonId === 166);

        // (e) Trigger 4 (onFocus) precedes trigger 5 and trigger 11 in [4, 5, 11]
        $gameTemp.clearPictureCallInfo();
        sp32._triggerHandler[4] = function() { return true; };
        var ok4 = sp32.callTouch(2);
        var focus4OrderOk = (ok4 && $gameTemp.pictureCommonId() === 165 && $gameTemp._winterHoverPicCommonId === 165);

        // (f) Opaque trigger 11 (isMoved) runs in Pass 2 and sets _winterHoverPicCommonId = 164
        $gameTemp.clearPictureCallInfo();
        sp31._triggerHandler[1] = function() { return false; };
        sp31._triggerHandler[11] = function() { return false; };
        sp32._triggerHandler[4] = function() { return false; };
        sp32._triggerHandler[5] = function() { return false; };
        sp32._triggerHandler[11] = function() { return true; };
        sp32._transparent = false;
        SceneManager._scene.updateTouchPictures();
        var trig11HoverOk = ($gameTemp.pictureCommonId() === 164 && $gameTemp._winterHoverPicCommonId === 164);

        return [pass1BeatsPass2, mode0ClickFirst, transp11Blocked, focus5OrderOk, focus4OrderOk, trig11HoverOk]
          .map(function(x){ return x ? '1' : '0'; }).join('');
      })()
    )JS", res, err), err);
    TEST_CHECK_MSG(res == "111111", "trigger 11 Pass 2 / transparency / order bitmask failed: " + res);

    // 2. setupPictureCommonEvent starts CE0164 (hover trigger 11) and yields 1 frame on code 119:
    //    G.__winterMapInterpFromHover MUST remain true across the yield so query_ui_input_state
    //    reports is_event_running == false and keeps open EMW 6 終了禁止 ambient!
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " var started = $gameMap.setupPictureCommonEvent();"
        " var flagAfterSetup = !!globalThis.__winterMapInterpFromHover;"
        " var clearedPending = ($gameTemp._winterHoverPicCommonId === 0);"
        " $gameMap._interpreter.update();" // executes var[911]=1 then yields 1 frame on code 119!
        " var yieldedRunning = $gameMap.isEventRunning();"
        " var flagDuringYield = !!globalThis.__winterMapInterpFromHover;"
        " var step1Val = ($gameVariables.value(911) === 1);"
        " return [started, flagAfterSetup, clearedPending, yieldedRunning, flagDuringYield, step1Val]"
        "   .map(function(x){ return x ? '1' : '0'; }).join('');"
        "})()", res, err), err);
    TEST_CHECK_MSG(res == "111111", "CE0164 hover code-119 yield setup failed: " + res);

    MvUiInputState ui{};
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_event_running,
                   "Hover-origin trigger-11 CE0164 yielding on code 119 must report is_event_running == false");
    TEST_CHECK_MSG(ui.is_hover_event_running,
                   "Hover-origin trigger-11 CE0164 yielding on code 119 must report is_hover_event_running == true");
    TEST_CHECK_MSG(!ui.has_blocking_message_window,
                   "Open EMW 6 終了禁止 bubble must remain ambient during trigger-11 CE0164 code-119 yield");
    TEST_CHECK_MSG(!ui.is_message_busy,
                   "Ambient EMW 6 bubble must not flip is_message_busy during trigger-11 CE0164 yield");

    // Resume frame 2 -> finishes past SKIP_HOVER -> terminate() clears __winterMapInterpFromHover
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " Graphics.frameCount++;"
        " $gameMap._interpreter.update();"
        " return (!$gameMap.isEventRunning() && !globalThis.__winterMapInterpFromHover && $gameVariables.value(911) === 2) ? '1' : '0';"
        "})()", res, err), err);
    TEST_CHECK_MSG(res == "1", "CE0164 resume + terminate must finish and clear __winterMapInterpFromHover");
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_event_running && !ui.is_hover_event_running,
                   "After hover CE terminates, both is_event_running and is_hover_event_running must be false");

    // 3. Contrast with Pass 1 click (trigger 1 -> CE0163): G.__winterMapInterpFromHover == false,
    //    so during its code 119 yield is_event_running == true, is_hover_event_running == false,
    //    and open EMW 6 DOES block!
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " __sp31._triggerHandler[1] = function() { return true; };"
        " SceneManager._scene.updateTouchPictures();"
        " var started = $gameMap.setupPictureCommonEvent();"
        " Graphics.frameCount++;"
        " $gameMap._interpreter.update();"
        " return (started && $gameMap.isEventRunning() && !globalThis.__winterMapInterpFromHover && $gameVariables.value(910) === 1) ? '1' : '0';"
        "})()", res, err), err);
    TEST_CHECK_MSG(res == "1", "Pass 1 click CE0163 must NOT set __winterMapInterpFromHover");
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_event_running, "Non-hover click event yielding on code 119 must report is_event_running == true");
    TEST_CHECK_MSG(!ui.is_hover_event_running,
                   "Non-hover click event yielding on code 119 must report is_hover_event_running == false");
    TEST_CHECK_MSG(ui.has_blocking_message_window,
                   "Non-hover running event with open unfinished EMW 6 must report has_blocking_message_window == true");

    // Verify early clear() also resets __winterMapInterpFromHover cleanly
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " $gameMap._interpreter.clear();"
        " __sp31._triggerHandler[1] = function() { return false; };"
        " SceneManager._scene.updateTouchPictures();"
        " $gameMap.setupPictureCommonEvent();"
        " var beforeClr = !!globalThis.__winterMapInterpFromHover;"
        " $gameMap._interpreter.clear();"
        " var afterClr = !!globalThis.__winterMapInterpFromHover;"
        " return (beforeClr && !afterClr) ? '1' : '0';"
        "})()", res, err), err);
    TEST_CHECK_MSG(res == "1", "Game_Interpreter.prototype.clear must reset __winterMapInterpFromHover");

    TEST_CHECK_MSG(bridge.js_error_count() == 0u, bridge.last_error());
    bridge.shutdown();
    std::printf("[TEST] Trigger-11 Pass-2 hover + code-119 yield + EMW 6 ambient preservation OK\n");
}

void test_scene_transition_input_clear_and_state_unit() {
    std::string err;
    vfs::RpgmvVfs vfs;

    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    const char* setup_js = R"JS(
      (function() {
        globalThis.Utils = {};
        globalThis.Decrypter = {};
        globalThis.Sprite = function Sprite() {};
        globalThis.WindowLayer = function WindowLayer() {};
        WindowLayer.prototype.initialize = function() {};
        globalThis.Bitmap = function Bitmap() {};
        globalThis.WebAudio = function WebAudio() {};
        globalThis.AudioManager = {};
        globalThis.Graphics = { frameCount: 1 };
        globalThis.Scene_Battle = function Scene_Battle() {};
        globalThis.Scene_Base = function Scene_Base() {};
        globalThis.Game_Message = function Game_Message() {};
        Game_Message.prototype.add = function() {};
        globalThis.$gameSwitches = { _data: new Array(200).fill(false) };
        globalThis.$gameVariables = { _data: new Array(200).fill(0) };
        globalThis.$gameSystem = {};
        globalThis.$dataMap = { width: 17, height: 13 };
        globalThis.$gamePlayer = { _transferring: false };
        globalThis.$gameMap = { _mapId: 4, _events: [], _interpreter: { _list: null }, isEventRunning: function() { return false; } };
        globalThis.$gameMessage = { _texts: [], _choices: [], _numInputVariableId: 0, _itemChoiceVariableId: 0 };

        globalThis.__inputClears = 0;
        globalThis.__touchClears = 0;
        globalThis.__origChangeCalls = 0;
        globalThis.Input = {
          _currentState: { ok: true },
          clear: function() {
            globalThis.__inputClears++;
            this._currentState = {};
          }
        };
        globalThis.TouchInput = {
          _triggered: true,
          _mousePressed: true,
          clear: function() {
            globalThis.__touchClears++;
            this._triggered = false;
            this._mousePressed = false;
          }
        };
        globalThis.SceneManager = {
          _scene: { constructor: { name: 'Scene_Map' }, _fadeDuration: 0 },
          _nextScene: null,
          _busy: false,
          isSceneChanging: function() { return !!this._nextScene; },
          isCurrentSceneBusy: function() { return !!this._busy; },
          changeScene: function() {
            globalThis.__origChangeCalls++;
            if (this.isSceneChanging() && !this.isCurrentSceneBusy()) {
              this._scene = this._nextScene;
              this._nextScene = null;
            }
          }
        };
      })();
    )JS";
    TEST_CHECK_MSG(bridge.eval_code(setup_js, "<scene_change_setup>", err), err);
    // Install hooks twice to verify _winterChangeSceneHooked idempotency (matches real 2-pass boot).
    TEST_CHECK_MSG(bridge.install_mv_post_hooks(err), err);
    TEST_CHECK_MSG(bridge.install_mv_post_hooks(err), err);

    // 1. query_ui_input_state().is_scene_changing mirrors SceneManager._nextScene != null
    MvUiInputState ui{};
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_scene_changing, "is_scene_changing must be false when _nextScene is null");

    TEST_CHECK_MSG(bridge.eval_code("SceneManager._nextScene = undefined;", "<sc_undef>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_scene_changing, "is_scene_changing must be false when _nextScene is undefined");

    TEST_CHECK_MSG(bridge.eval_code(
        "SceneManager._nextScene = { constructor: { name: 'Scene_Save' }, _fadeDuration: 0 };",
        "<sc_next_obj>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_scene_changing, "is_scene_changing must be true when _nextScene is non-null object");
    TEST_CHECK_MSG(ui.is_loading_transition, "is_loading_transition must remain true when _nextScene is non-null");

    // Even when _scene is null (initial boot), _nextScene non-null must report is_scene_changing == true.
    TEST_CHECK_MSG(bridge.eval_code(
        "var __savedScene = SceneManager._scene; SceneManager._scene = null;",
        "<sc_null_cur>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_scene_changing, "is_scene_changing must be true when _scene is null and _nextScene is object");
    TEST_CHECK_MSG(bridge.eval_code("SceneManager._scene = __savedScene;", "<sc_restore_cur>", err), err);

    // 2. SceneManager.changeScene() does NOT clear Input/TouchInput when !isSceneChanging()
    std::string res;
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        SceneManager._nextScene = null;
        SceneManager._busy = false;
        Input._currentState = { ok: true };
        TouchInput._triggered = true;
        TouchInput._mousePressed = true;
        SceneManager.changeScene();
        var noSwitchPreserved = (__inputClears === 0 && __touchClears === 0 &&
                                 Input._currentState.ok === true && TouchInput._triggered === true);

        // 3. SceneManager.changeScene() does NOT clear when isCurrentSceneBusy() is true
        SceneManager._nextScene = { constructor: { name: 'Scene_Save' }, _fadeDuration: 0 };
        SceneManager._busy = true;
        SceneManager.changeScene();
        var busyPreserved = (__inputClears === 0 && __touchClears === 0 &&
                             SceneManager._nextScene !== null &&
                             Input._currentState.ok === true && TouchInput._triggered === true);

        // 4. SceneManager.changeScene() DOES clear Input & TouchInput (exactly once) on actual switch
        SceneManager._busy = false;
        SceneManager.changeScene();
        var switchedCleared = (__inputClears === 1 && __touchClears === 1 &&
                               SceneManager._nextScene === null &&
                               SceneManager._scene.constructor.name === 'Scene_Save' &&
                               !Input._currentState.ok && !TouchInput._triggered && !TouchInput._mousePressed);

        // 5. Zero properties stored on $gameSystem
        var cleanSaveObj = (Object.keys($gameSystem).length === 0);

        return [noSwitchPreserved, busyPreserved, switchedCleared, cleanSaveObj]
          .map(function(x){ return x ? '1' : '0'; }).join('');
      })()
    )JS", res, err), err);
    TEST_CHECK_MSG(res == "1111", "SceneManager.changeScene input-clear contract failed: " + res);

    // Post-switch query_ui_input_state reflects _nextScene == null -> is_scene_changing == false
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_scene_changing, "is_scene_changing must clear to false after changeScene commits");
    TEST_CHECK_MSG(!ui.is_map_scene && ui.is_choice_or_menu, "Post-switch Scene_Save must report non-map menu state");

    TEST_CHECK_MSG(bridge.js_error_count() == 0u, bridge.last_error());
    bridge.shutdown();
    std::printf("[TEST] SceneManager.changeScene input clear + is_scene_changing OK\n");
}

void test_hover_wait_and_diary_pic_filter_unit() {
    TempDir tmp;
    write_bytes(tmp.path / "data" / "System.json",
                R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})");
    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK_MSG(vfs.mount(tmp.path.string(), err), err);

    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    const char* setup_js = R"JS(
      (function() {
        globalThis.__winterPluginsLoaded = true;
        globalThis.Utils = {};
        globalThis.Decrypter = {};
        globalThis.Sprite = function Sprite() {};
        globalThis.WindowLayer = function WindowLayer() {};
        WindowLayer.prototype.initialize = function() {};
        globalThis.Bitmap = function Bitmap() {};
        globalThis.WebAudio = function WebAudio() {};
        globalThis.AudioManager = {};
        globalThis.Graphics = { frameCount: 1 };
        globalThis.TouchInput = { isReleased: function() { return false; } };
        globalThis.Scene_Battle = function Scene_Battle() {};
        globalThis.Scene_Base = function Scene_Base() {};
        Scene_Base.prototype.updateTouchPictures = function() {};
        globalThis.Game_Message = function Game_Message() {};
        Game_Message.prototype.add = function() {};

        globalThis.Game_Interpreter = function Game_Interpreter() { this.clear(); };
        Game_Interpreter.prototype.clear = function() {
          this._mapId = 0; this._eventId = 0; this._list = null;
          this._index = 0; this._waitCount = 0; this._waitMode = '';
          this._branch = {}; this._childInterpreter = null;
          this._frameCount = 0; this._freezeChecker = 0;
        };
        Game_Interpreter.prototype.setup = function(list, eventId) {
          this.clear(); this._list = list; this._eventId = eventId || 0;
        };
        Game_Interpreter.prototype.setupFromPicture = function(list) {
          this.setup(list, null);
        };
        Game_Interpreter.prototype.isRunning = function() { return !!this._list; };
        Game_Interpreter.prototype.terminate = function() { this._list = null; };
        Game_Interpreter.prototype.updateChild = function() { return false; };
        Game_Interpreter.prototype.updateWaitMode = function() { return false; };
        Game_Interpreter.prototype.wait = function(d) { this._waitCount = d; };
        Game_Interpreter.prototype.jumpTo = function(index) { this._index = index; };
        Game_Interpreter.prototype.executeCommand = function() {
          var cmd = this._list && this._list[this._index];
          if (!cmd) { this.terminate(); return false; }
          if (cmd.code === 230) { this.wait(cmd.parameters[0]); }
          this._index++;
          return true;
        };
        Game_Interpreter.prototype.update = function() {};

        globalThis.Game_Map = function Game_Map() {
          this._mapId = 4;
          this._interpreter = new Game_Interpreter();
          this._events = [];
          this._anyEventStarting = false;
        };
        Game_Map.prototype.isEventRunning = function() { return this._interpreter.isRunning(); };
        Game_Map.prototype.isAnyEventStarting = function() { return !!this._anyEventStarting; };
        Game_Map.prototype.setupPictureCommonEvent = function() {
          var commonId = $gameTemp.pictureCommonId();
          var ev = $dataCommonEvents[commonId];
          var ok = false;
          if (commonId > 0 && !this.isEventRunning() && ev) {
            this._interpreter.setupFromPicture(ev.list);
            ok = true;
          }
          $gameTemp.clearPictureCallInfo();
          return ok;
        };

        globalThis.Sprite_Picture = function Sprite_Picture(pid, x, y, w, h, opacity) {
          this._pictureId = pid;
          this.visible = true;
          this.opacity = opacity;
          this.worldAlpha = 1.0;
          this._onMouse = false;
          this._outMouse = false;
          this._transparent = false;
          this._triggerHandler = [];
          this.anchor = { x: 0, y: 0 };
          this.worldTransform = { a: 1, b: 0, c: 0, d: 1, tx: x, ty: y };
          this.texture = { frame: { x: 0, y: 0, width: w, height: h }, baseTexture: null };
        };
        Sprite_Picture.prototype.isTouchable = function() { return true; };
        Sprite_Picture.prototype.isTransparent = function() { return !!this._transparent; };
        Sprite_Picture.prototype.callTouch = function() {};
        Sprite_Picture.prototype.fireTouchEvent = function(commandIds, i) {
          $gameTemp.onTouchPicture(commandIds[i], this._pictureId);
        };

        globalThis.$gameSwitches = {
          _data: new Array(2000).fill(false),
          value: function(id) { return !!this._data[id]; },
          setValue: function(id, v) { this._data[id] = !!v; }
        };
        globalThis.$gameVariables = {
          _data: new Array(2000).fill(0),
          value: function(id) { return this._data[id] || 0; },
          setValue: function(id, v) { this._data[id] = v; }
        };
        globalThis.$dataSystem = { switches: new Array(2000), variables: new Array(2000) };
        globalThis.$gameSystem = {};
        globalThis.$dataMap = { width: 17, height: 13 };
        globalThis.$gamePlayer = { _transferring: false };
        globalThis.$gameMessage = {
          _texts: [], _choices: [], _numInputVariableId: 0, _itemChoiceVariableId: 0,
          _permissionClose: true, _canMovePlayer: false, _lastText: false
        };
        globalThis.$gameTemp = {
          _pictureCommonId: 0,
          _touchPictureId: 0,
          pictureCommonId: function() { return this._pictureCommonId; },
          clearPictureCallInfo: function() { this._pictureCommonId = 0; this._touchPictureId = 0; },
          onTouchPicture: function(cid, pid) {
            if ($gameMap.isEventRunning()) return;
            this._pictureCommonId = cid;
            this._touchPictureId = pid;
          }
        };
        globalThis.$gameScreen = {
          _brightness: 255,
          _pictures: [],
          _pictureCidArray: [],
          _pictureDidArray: [],
          realPictureId: function(id) { return id; },
          getPictureCid: function(id) { return this._pictureCidArray[id] || null; }
        };
        globalThis.$gameMap = new Game_Map();
        // CE0302 (Diary hover onFocus trigger 4) contains this.wait(1) (code 230)
        globalThis.$dataCommonEvents = [];
        globalThis.$dataCommonEvents[302] = {
          id: 302,
          list: [
            { code: 122, indent: 0, parameters: [920, 920, 0, 0, 1] },
            { code: 230, indent: 0, parameters: [1] },
            { code: 122, indent: 0, parameters: [920, 920, 0, 0, 2] },
            { code: 0, indent: 0, parameters: [] }
          ]
        };

        // DiaryScreen (Map004 + Sw[279]=true) pictures:
        // #5..8 (tabs), #14 (left arrow), #15 (right arrow), #17 (secret), plus dead Diary_Judgment #19/#20 (opacity=1)
        $gameSwitches._data[279] = true;
        var diarySpecs = [
          [5, 40, 60, 80, 36, 255],
          [6, 40, 100, 80, 36, 255],
          [7, 40, 140, 80, 36, 255],
          [8, 40, 180, 80, 36, 255],
          [14, 113, 175, 32, 39, 255],
          [15, 600, 175, 32, 39, 255],
          [17, 650, 30, 60, 40, 255],
          [19, 162, 46, 202, 300, 1],
          [20, 390, 46, 202, 300, 1]
        ];
        var diarySprites = [];
        for (var i = 0; i < diarySpecs.length; i++) {
          var s = diarySpecs[i];
          var sp = new Sprite_Picture(s[0], s[1], s[2], s[3], s[4], s[5]);
          diarySprites.push(sp);
          var c = []; c[1] = 301; c[4] = 302;
          $gameScreen._pictureCidArray[s[0]] = c;
        }
        globalThis.__diarySprites = diarySprites;
        globalThis.__diaryP15 = diarySprites[5];
        globalThis.__diaryP19 = diarySprites[7];
        globalThis.__diaryP20 = diarySprites[8];

        globalThis.SceneManager = {
          _nextScene: null,
          isNextScene: function() { return false; },
          _scene: {
            constructor: { name: 'Scene_Map' },
            _fadeDuration: 0,
            _messageWindow: { visible: false, openness: 0, _gameMessage: $gameMessage },
            _messageExWindows: [],
            _spriteset: { _pictureContainer: { children: diarySprites } },
            updateTouchPictures: function() { return Scene_Base.prototype.updateTouchPictures.call(this); }
          }
        };
      })();
    )JS";
    TEST_CHECK_MSG(bridge.eval_code(setup_js, "<hover_wait_diary_setup>", err), err);
    TEST_CHECK_MSG(bridge.install_mv_post_hooks(err), err);

    auto has_target = [](const MvUiInputState& st, int pid) -> bool {
        for (const auto& t : st.targets) {
            if (t.id == pid) return true;
        }
        return false;
    };

    // 1. DiaryScreen (Map004 + Sw[279]): Pic #19 & #20 (opacity=1) MUST be excluded,
    //    while #5..8, #14, #15, #17 remain exported.
    MvUiInputState ui{};
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.gameplay_mode == MvGameplayMode::DiaryScreen, "Expected DiaryScreen mode");
    TEST_CHECK_MSG(!ui.is_event_running && !ui.is_hover_event_running,
                   "Idle DiaryScreen must have is_event_running == false and is_hover_event_running == false");
    for (int keep_id : {5, 6, 7, 8, 14, 15, 17}) {
        TEST_CHECK_MSG(has_target(ui, keep_id), "DiaryScreen must keep interactive target");
    }
    TEST_CHECK_MSG(!has_target(ui, 19) && !has_target(ui, 20),
                   "DiaryScreen must exclude opacity=1 dead Diary_Judgment Pic #19 & #20");

    // Boundary check: opacity=2.0 still excluded; opaque Pic #19 (opacity=255) NOT excluded
    TEST_CHECK_MSG(bridge.eval_code("__diaryP19.opacity = 255; __diaryP20.opacity = 2;",
                                    "<diary_opacity_edge>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(has_target(ui, 19), "DiaryScreen must NOT filter opaque Pic #19 (opacity > 2)");
    TEST_CHECK_MSG(!has_target(ui, 20), "DiaryScreen must filter Pic #20 at boundary opacity == 2");
    TEST_CHECK_MSG(bridge.eval_code("__diaryP19.opacity = 1; __diaryP20.opacity = 1;",
                                    "<diary_opacity_restore>", err), err);

    // 2. Hover CE0302 with this.wait(1) (trigger 4 onFocus on Pic #15):
    //    During wait(1), is_event_running == false AND is_hover_event_running == true!
    std::string res;
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " __diaryP15._triggerHandler[4] = function() { return true; };"
        " SceneManager._scene.updateTouchPictures();"
        " var started = $gameMap.setupPictureCommonEvent();"
        " $gameMap._interpreter.update();" // executes var[920]=1 then pauses on this.wait(1)
        " return (started && $gameMap.isEventRunning() && !!globalThis.__winterMapInterpFromHover && $gameVariables.value(920) === 1) ? '1' : '0';"
        "})()", res, err), err);
    TEST_CHECK_MSG(res == "1", "CE0302 hover wait(1) setup failed");

    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_event_running,
                   "Hover CE0302 paused on this.wait(1) must mask is_event_running to false");
    TEST_CHECK_MSG(ui.is_hover_event_running,
                   "Hover CE0302 paused on this.wait(1) must set is_hover_event_running == true");

    // When a real map event is starting (isAnyEventStarting() === true), do NOT mask as hover!
    TEST_CHECK_MSG(bridge.eval_code("$gameMap._anyEventStarting = true;", "<any_ev_starting>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_event_running && !ui.is_hover_event_running,
                   "isAnyEventStarting() must report is_event_running == true and is_hover_event_running == false");
    TEST_CHECK_MSG(bridge.eval_code("$gameMap._anyEventStarting = false;", "<any_ev_clear>", err), err);

    // Next frame: CE0302 finishes after wait(1) -> both flags clear to false
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " Graphics.frameCount++;"
        " $gameMap._interpreter.update();"
        " return (!$gameMap.isEventRunning() && !globalThis.__winterMapInterpFromHover && $gameVariables.value(920) === 2) ? '1' : '0';"
        "})()", res, err), err);
    TEST_CHECK_MSG(res == "1", "CE0302 must finish on next frame after wait(1)");
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_event_running && !ui.is_hover_event_running,
                   "After CE0302 finishes, is_event_running and is_hover_event_running must both be false");

    // 3. Fallback `_winterFromHover` directly on `$gameMap._interpreter` (when global mirror is false)
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameMap._interpreter.setup([{ code: 230, indent: 0, parameters: [1] }, { code: 0, indent: 0, parameters: [] }], 0);"
        "globalThis.__winterMapInterpFromHover = false;"
        "$gameMap._interpreter._winterFromHover = true;",
        "<interp_hover_fallback>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_event_running && ui.is_hover_event_running,
                   "_interpreter._winterFromHover fallback must set is_hover_event_running == true and is_event_running == false");
    // Non-hover running event must report is_event_running == true and is_hover_event_running == false
    TEST_CHECK_MSG(bridge.eval_code("$gameMap._interpreter._winterFromHover = false;",
                                    "<interp_non_hover>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_event_running && !ui.is_hover_event_running,
                   "Non-hover running interpreter must report is_event_running == true and is_hover_event_running == false");
    TEST_CHECK_MSG(bridge.eval_code("$gameMap._interpreter.clear();", "<interp_clr>", err), err);

    // 4. SleepDrag (Map018 + Sw[301]=true): MUST STILL export opacity=1 interactive hit zones
    //    Pic #25..28 (and must NOT apply the DiaryScreen-only Pic #19/#20 filter)!
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        $gameSwitches._data[279] = false;
        $gameMap._mapId = 18;
        $gameSwitches._data[301] = true;
        $gameScreen._pictureCidArray = [];
        var sleepSprites = [];
        var pids = [19, 20, 25, 26, 27, 28];
        for (var i = 0; i < pids.length; i++) {
          var pid = pids[i];
          var sp = new Sprite_Picture(pid, 60 + i * 95, 120, 80, 80, 1);
          sleepSprites.push(sp);
          var c = []; c[1] = 396; c[4] = 397;
          $gameScreen._pictureCidArray[pid] = c;
        }
        SceneManager._scene._spriteset._pictureContainer = { children: sleepSprites };
      })();
    )JS", "<sleep_drag_opacity1_setup>", err), err);

    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.gameplay_mode == MvGameplayMode::SleepDrag, "Expected SleepDrag mode");
    for (int pid : {19, 20, 25, 26, 27, 28}) {
        TEST_CHECK_MSG(has_target(ui, pid),
                       "SleepDrag must STILL export opacity=1 interactive hit zones (Pic #25..28 & non-Diary #19/#20)");
    }

    TEST_CHECK_MSG(bridge.js_error_count() == 0u, bridge.last_error());
    bridge.shutdown();
    std::printf("[TEST] Hover CE wait(1)/fallback is_hover_event_running + DiaryScreen #19/#20 filter + SleepDrag #25..28 preservation OK\n");
}

void test_wave7_perf_gc_spin_and_telemetry_unit() {
    std::printf("[TEST] Wave 7: JS_SetGCHook, boost_scope_cb ('G'/'S'), pure spin-wait 112..413 O(1) yield, interpreter walk & blackout telemetry...\n");
    TempDir tmp;
    write_bytes(tmp.path / "data" / "System.json",
                R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})");

    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK_MSG(vfs.mount(tmp.path.string(), err), err);

    std::vector<std::pair<bool, char>> boost_events;
    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;
    cfg.full_ram_mode = true;
    cfg.boost_scope_cb = [&](bool enabled, char reason) {
        boost_events.emplace_back(enabled, reason);
    };

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    const char* setup_js = R"JS(
      (function() {
        globalThis.__winterPluginsLoaded = true;
        globalThis.Utils = {
          isNwjs: function() { return false; },
          isMobileDevice: function() { return false; },
          isMobileSafari: function() { return false; },
          isAndroidChrome: function() { return false; },
          isOptionValid: function() { return false; }
        };
        globalThis.Decrypter = { hasEncryptedImages: false, hasEncryptedAudio: false, checkImgIgnore: function() { return true; } };
        globalThis.Graphics = { _width: 745, _height: 400, frameCount: 1 };
        globalThis.Input = { clear: function() {} };
        globalThis.TouchInput = { clear: function() {} };
        globalThis.Bitmap = function() {};
        globalThis.Sprite = function() {};
        globalThis.WindowLayer = function() {};
        globalThis.WindowLayer.prototype = { initialize: function() {} };
        globalThis.WebAudio = function() {};
        globalThis.AudioManager = {};
        globalThis.Scene_Battle = function() {};
        globalThis.Scene_Base = function() {};
        globalThis.Game_Message = function() {};
        Game_Message.prototype.add = function() {};
        globalThis.Sprite_Picture = function() {};
        globalThis.Sprite_Picture.prototype = {};
        globalThis.Window_Base = function() {};
        globalThis.Window_Base.prototype = {};
        globalThis.Window_Message = function() {};
        globalThis.Window_Message.prototype = {};

        globalThis.$dataSystem = {
          switches: new Array(2000).fill(''),
          variables: new Array(2000).fill('')
        };
        globalThis.$dataCommonEvents = [];
        globalThis.$dataMap = { events: [] };

        globalThis.Game_Switches = function() { this._data = []; };
        Game_Switches.prototype.value = function(id) { return !!this._data[id]; };
        Game_Switches.prototype.setValue = function(id, v) { this._data[id] = !!v; };
        Game_Switches.prototype.onChange = function() {};

        globalThis.Game_Variables = function() { this._data = []; };
        Game_Variables.prototype.value = function(id) { return this._data[id] || 0; };
        Game_Variables.prototype.setValue = function(id, v) { this._data[id] = v; };
        Game_Variables.prototype.onChange = function() {};

        globalThis.Game_Interpreter = function(depth) {
          this._depth = depth || 0;
          this.clear();
        };
        Game_Interpreter.prototype.clear = function() {
          this._mapId = 0;
          this._eventId = 0;
          this._list = null;
          this._index = 0;
          this._waitCount = 0;
          this._waitMode = '';
          this._branch = {};
          this._childInterpreter = null;
          this._freezeChecker = 0;
          this._frameCount = 0;
        };
        Game_Interpreter.prototype.setup = function(list, eventId) {
          this.clear();
          this._mapId = $gameMap.mapId();
          this._eventId = eventId || 0;
          this._list = list;
        };
        Game_Interpreter.prototype.isOnCurrentMap = function() { return this._mapId === $gameMap.mapId(); };
        Game_Interpreter.prototype.isRunning = function() { return !!this._list; };
        Game_Interpreter.prototype.currentCommand = function() { return this._list ? this._list[this._index] : null; };
        Game_Interpreter.prototype.nextEventCode = function() {
          var c = this._list ? this._list[this._index + 1] : null;
          return c ? c.code : 0;
        };
        Game_Interpreter.prototype.terminate = function() { this._list = null; };
        Game_Interpreter.prototype.updateChild = function() {
          if (this._childInterpreter) {
            this._childInterpreter.update();
            if (this._childInterpreter.isRunning()) return true;
            this._childInterpreter = null;
          }
          return false;
        };
        Game_Interpreter.prototype.updateWaitMode = function() { return false; };
        Game_Interpreter.prototype.jumpTo = function(index) { this._index = index; };
        Game_Interpreter.prototype.command112 = function() { return true; };
        Game_Interpreter.prototype.command413 = function() {
          do { this._index--; } while (this.currentCommand().indent !== this._indent);
          return true;
        };
        Game_Interpreter.prototype.command113 = function() {
          var depth = 0;
          while (this._index < this._list.length - 1) {
            this._index++;
            var c = this.currentCommand();
            if (c.code === 112) depth++;
            if (c.code === 413) { if (depth > 0) depth--; else break; }
          }
          return true;
        };
        Game_Interpreter.prototype.command117 = function() {
          var ce = $dataCommonEvents[this._params[0]];
          if (ce) {
            var evId = this.isOnCurrentMap() ? this._eventId : 0;
            this.setupChild(ce.list, evId);
          }
          return true;
        };
        Game_Interpreter.prototype.setupChild = function(list, eventId) {
          this._childInterpreter = new Game_Interpreter(this._depth + 1);
          this._childInterpreter.setup(list, eventId);
        };
        Game_Interpreter.prototype.command119 = function() { return true; };
        Game_Interpreter.prototype.command121 = function() {
          for (var i = this._params[0]; i <= this._params[1]; i++) {
            $gameSwitches.setValue(i, this._params[2] === 0);
          }
          return true;
        };
        Game_Interpreter.prototype.operateVariable = function(varId, opType, value) {
          var cur = $gameVariables.value(varId);
          if (opType === 0) $gameVariables.setValue(varId, value);
          else if (opType === 1) $gameVariables.setValue(varId, cur + value);
          else if (opType === 2) $gameVariables.setValue(varId, cur - value);
        };
        Game_Interpreter.prototype.command122 = function() {
          var val = 0;
          if (this._params[3] === 0) val = this._params[4];
          else if (this._params[3] === 1) val = $gameVariables.value(this._params[4]);
          else if (this._params[3] === 2) {
            val = this._params[4] + Math.floor(Math.random() * (this._params[5] - this._params[4] + 1));
          }
          for (var i = this._params[0]; i <= this._params[1]; i++) {
            this.operateVariable(i, this._params[2], val);
          }
          return true;
        };
        Game_Interpreter.prototype.command230 = function() {
          this._waitCount = this._params[0];
          return true;
        };
        Game_Interpreter.prototype.command355 = function() {
          eval(this._params[0]);
          return true;
        };
        Game_Interpreter.prototype.executeCommand = function() {
          var cmd = this.currentCommand();
          if (cmd) {
            this._params = cmd.parameters;
            this._indent = cmd.indent;
            var fn = 'command' + cmd.code;
            if (typeof this[fn] === 'function') {
              if (!this[fn]()) return false;
            }
            this._index++;
          } else {
            this.terminate();
          }
          return true;
        };
        Game_Interpreter.prototype.update = function() {
          while (this.isRunning()) {
            if (this.updateChild()) break;
            if (this._waitCount > 0) { this._waitCount--; break; }
            if (!this.executeCommand()) break;
            if (++this._freezeChecker >= 100000) break;
          }
        };

        globalThis.$gameSwitches = new Game_Switches();
        globalThis.$gameVariables = new Game_Variables();
        globalThis.$gameSystem = {};
        globalThis.$gameParty = { inBattle: function() { return false; } };
        globalThis.$gameScreen = { _brightness: 255, _pictures: [], _pictureCidArray: [], _pictureDidArray: [] };
        globalThis.$gamePlayer = { _transferring: false };
        globalThis.$gameMessage = {
          _texts: [], _choices: [], _numInputVariableId: 0, _itemChoiceVariableId: 0,
          _permissionClose: true, _lastText: false, _canMovePlayer: false,
          isBusy: function() { return this._texts.length > 0 || this._choices.length > 0; },
          isChoice: function() { return this._choices.length > 0; },
          isNumberInput: function() { return false; },
          isItemChoice: function() { return false; }
        };
        globalThis.$gameMap = {
          _mapId: 10,
          _interpreter: new Game_Interpreter(0),
          mapId: function() { return this._mapId; },
          isEventRunning: function() { return this._interpreter.isRunning(); },
          isAnyEventStarting: function() { return false; }
        };

        function Scene_Map() {
          this._fadeDuration = 0;
          this._windowLayer = { children: [] };
          this._spriteset = { _pictureContainer: { children: [] } };
        }
        function Scene_Save() {
          this._fadeDuration = 0;
        }
        globalThis.Scene_Map = Scene_Map;
        globalThis.Scene_Save = Scene_Save;
        globalThis.SceneManager = {
          _scene: new Scene_Map(),
          _nextScene: null,
          _deltaTime: 1/60,
          _accumulator: 0,
          isSceneChanging: function() { return this._nextScene !== null; },
          isCurrentSceneBusy: function() { return false; },
          changeScene: function() {}
        };
        globalThis.DataManager = {
          onLoad: function() {},
          saveGameWithoutRescue: function(id) {
            if (id === 99) throw new Error('simulated save error');
            return true;
          },
          loadGameWithoutRescue: function(id) {
            if (id === 99) throw new Error('simulated load error');
            return true;
          }
        };
        globalThis.__housePrewarmCalls = 0;
        globalThis._winterPrewarmMap10HouseSlots = function() {
          globalThis.__housePrewarmCalls++;
        };
      })();
    )JS";
    TEST_CHECK_MSG(bridge.eval_code(setup_js, "<wave7_setup>", err), err);
    TEST_CHECK_MSG(bridge.install_mv_post_hooks(err), err);

    // Override _winterPrewarmMap10HouseSlots AFTER install_mv_post_hooks to count Sw[1160]=OFF triggers.
    TEST_CHECK_MSG(bridge.eval_code(
        "globalThis._winterPrewarmMap10HouseSlots = function() { globalThis.__housePrewarmCalls++; };",
        "<wave7_prewarm_spy>", err), err);

    // -------------------------------------------------------------------------
    // 1. Pure spin-wait 112..413 O(1) yield (exact Map010 EV78 / EV5 pattern)
    // -------------------------------------------------------------------------
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        $gameVariables.setValue(1312, 0);
        $gameVariables.setValue(99, 0);
        $gameSwitches.setValue(50, false);
        var spinList = [
          { code: 112, indent: 0, parameters: [] },                    // [0] Loop
          { code: 111, indent: 1, parameters: [1, 1312, 0, 11, 0] },   // [1] If Var[1312] == 11
          { code: 121, indent: 2, parameters: [50, 50, 0] },           // [2]   Sw[50] = ON
          { code: 119, indent: 2, parameters: ['done'] },              // [3]   Jump 'done'
          { code: 412, indent: 1, parameters: [] },                    // [4] EndIf
          { code: 413, indent: 0, parameters: [] },                    // [5] Repeat Above
          { code: 118, indent: 0, parameters: ['done'] },              // [6] Label 'done'
          { code: 122, indent: 0, parameters: [99, 99, 0, 0, 777] },   // [7] Var[99] = 777
          { code: 0, indent: 0, parameters: [] }                       // [8] End
        ];
        $gameMap._interpreter.setup(spinList, 78);
        globalThis.__stepInterp = function() {
          Graphics.frameCount++;
          $gameMap._interpreter.update();
        };
      })();
    )JS", "<wave7_spin_setup>", err), err);

    auto run_raf_step = [&](const char* js_call) {
        std::string code = std::string("requestAnimationFrame(function(){ ") + js_call + " });";
        TEST_CHECK_MSG(bridge.eval_code(code, "<wave7_raf>", err), err);
        bridge.step_frame(1.0 / 60.0);
    };

    std::string res;
    for (int f = 0; f < 3; ++f) {
        if (f == 1) TEST_CHECK_MSG(bridge.eval_code("$gameVariables.setValue(1312, 5);", "<v5>", err), err);
        if (f == 2) TEST_CHECK_MSG(bridge.eval_code("$gameVariables.setValue(1312, 10);", "<v10>", err), err);
        run_raf_step("__stepInterp();");
        TEST_CHECK_MSG(bridge.last_step_perf().interp_spin_yields == 1u,
                       "Pure spin-wait 112..413 must yield in O(1) and increment interp_spin_yields");
        TEST_CHECK_MSG(bridge.eval_to_string(
            "($gameMap._interpreter._index === 0 && $gameMap._interpreter._freezeChecker === 0 && "
            "!$gameSwitches.value(50) && $gameVariables.value(99) === 0) ? '1' : '0'",
            res, err), err);
        TEST_CHECK_MSG(res == "1",
                       "Pure spin-wait must park at matching 112 (_index=0) with freezeChecker=0");
    }

    // Now satisfy Var[1312] == 11 -> next frame MUST NOT skip [1] 111!
    TEST_CHECK_MSG(bridge.eval_code("$gameVariables.setValue(1312, 11);", "<v11>", err), err);
    run_raf_step("__stepInterp();");
    TEST_CHECK_MSG(bridge.last_step_perf().interp_spin_yields == 0u,
                   "Satisfied spin-wait must break out without spin-yielding");
    TEST_CHECK_MSG(bridge.eval_to_string(
        "($gameSwitches.value(50) === true && $gameMap._interpreter._index === 7) ? '1' : '0'",
        res, err), err);
    TEST_CHECK_MSG(res == "1", "Loop body condition [1] 111 must execute on next frame and jump to label");

    run_raf_step("__stepInterp();");
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(!$gameMap._interpreter.isRunning() && $gameVariables.value(99) === 777) ? '1' : '0'",
        res, err), err);
    TEST_CHECK_MSG(res == "1", "Post-loop commands must run to completion cleanly");

    // -------------------------------------------------------------------------
    // 2. Non-pure loops (counter, random roll, script, wait) NEVER falsely yield
    // -------------------------------------------------------------------------
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        // 2a. Counter loop: Var[10] += 1 until Var[10] >= 50 -> Break (code 113)
        $gameVariables.setValue(10, 0);
        $gameVariables.setValue(11, 0);
        var counterList = [
          { code: 112, indent: 0, parameters: [] },
          { code: 122, indent: 1, parameters: [10, 10, 1, 0, 1] },    // Var[10] += 1 (op=7)
          { code: 111, indent: 1, parameters: [1, 10, 0, 50, 1] },   // If Var[10] >= 50
          { code: 113, indent: 2, parameters: [] },                  //   Break Loop
          { code: 412, indent: 1, parameters: [] },
          { code: 413, indent: 0, parameters: [] },
          { code: 122, indent: 0, parameters: [11, 11, 0, 0, 1] },
          { code: 0, indent: 0, parameters: [] }
        ];
        $gameMap._interpreter.setup(counterList, 49);
      })();
    )JS", "<wave7_counter_loop>", err), err);
    run_raf_step("__stepInterp();");
    TEST_CHECK_MSG(bridge.last_step_perf().interp_spin_yields == 0u,
                   "Counter loop must NEVER trigger interp_spin_yields");
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(!$gameMap._interpreter.isRunning() && $gameVariables.value(10) === 50 && $gameVariables.value(11) === 1) ? '1' : '0'",
        res, err), err);
    TEST_CHECK_MSG(res == "1", "Counter loop must converge in a single frame");

    // 2b. Random-roll loop (CE0897..906 pattern): Var[20] = Random(1..4) until == 3
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        $gameVariables.setValue(20, 0);
        $gameVariables.setValue(21, 0);
        var randList = [
          { code: 112, indent: 0, parameters: [] },
          { code: 122, indent: 1, parameters: [20, 20, 0, 2, 1, 4] }, // Var[20] = Random(1..4)
          { code: 111, indent: 1, parameters: [1, 20, 0, 3, 0] },    // If Var[20] == 3
          { code: 113, indent: 2, parameters: [] },
          { code: 412, indent: 1, parameters: [] },
          { code: 413, indent: 0, parameters: [] },
          { code: 122, indent: 0, parameters: [21, 21, 0, 0, 1] },
          { code: 0, indent: 0, parameters: [] }
        ];
        $gameMap._interpreter.setup(randList, 897);
      })();
    )JS", "<wave7_rand_loop>", err), err);
    run_raf_step("__stepInterp();");
    TEST_CHECK_MSG(bridge.last_step_perf().interp_spin_yields == 0u,
                   "Random-roll loop must NEVER falsely spin-yield");
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(!$gameMap._interpreter.isRunning() && $gameVariables.value(20) === 3 && $gameVariables.value(21) === 1) ? '1' : '0'",
        res, err), err);
    TEST_CHECK_MSG(res == "1", "Random-roll loop must converge in 1 frame");

    // 2c. Script (code 355) & Wait (code 230) loops never falsely spin-yield
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        globalThis.__scriptLoopN = 0;
        var swList = [
          { code: 112, indent: 0, parameters: [] },
          { code: 355, indent: 1, parameters: ['globalThis.__scriptLoopN++;'] },
          { code: 111, indent: 1, parameters: [1, 30, 0, 1, 0] },
          { code: 113, indent: 2, parameters: [] },
          { code: 412, indent: 1, parameters: [] },
          { code: 230, indent: 1, parameters: [1] },
          { code: 413, indent: 0, parameters: [] },
          { code: 0, indent: 0, parameters: [] }
        ];
        $gameVariables.setValue(30, 0);
        $gameMap._interpreter.setup(swList, 12);
      })();
    )JS", "<wave7_script_wait_loop>", err), err);
    run_raf_step("__stepInterp();");
    TEST_CHECK_MSG(bridge.last_step_perf().interp_spin_yields == 0u,
                   "Script+Wait loop must not increment interp_spin_yields");
    TEST_CHECK_MSG(bridge.eval_to_string("String(globalThis.__scriptLoopN)", res, err), err);
    TEST_CHECK_MSG(res == "1", "Script+Wait loop should execute 1 iteration then wait(1)");
    TEST_CHECK_MSG(bridge.eval_code("$gameVariables.setValue(30, 1);", "<v30>", err), err);
    run_raf_step("__stepInterp();"); // consumes wait(1)
    run_raf_step("__stepInterp();"); // executes iteration 2 and breaks
    TEST_CHECK_MSG(bridge.last_step_perf().interp_spin_yields == 0u, "Still 0 spin yields");
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(!$gameMap._interpreter.isRunning() && globalThis.__scriptLoopN === 2) ? '1' : '0'",
        res, err), err);
    TEST_CHECK_MSG(res == "1", "Script+Wait loop must complete after condition met");

    // -------------------------------------------------------------------------
    // 3. Nested loops (converging + pure inner spin-wait) + O(1) command413 + unmatched 413
    // -------------------------------------------------------------------------
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        $gameVariables.setValue(40, 0); // outer count
        $gameVariables.setValue(41, 0); // inner count
        $gameVariables.setValue(42, 0); // total inner steps
        var nestedList = [
          { code: 112, indent: 0, parameters: [] },
          { code: 122, indent: 1, parameters: [41, 41, 0, 0, 0] },
          { code: 112, indent: 1, parameters: [] },
          { code: 122, indent: 2, parameters: [41, 41, 1, 0, 1] },
          { code: 122, indent: 2, parameters: [42, 42, 1, 0, 1] },
          { code: 111, indent: 2, parameters: [1, 41, 0, 4, 1] },
          { code: 113, indent: 3, parameters: [] },
          { code: 412, indent: 2, parameters: [] },
          { code: 413, indent: 1, parameters: [] },
          { code: 122, indent: 1, parameters: [40, 40, 1, 0, 1] },
          { code: 111, indent: 1, parameters: [1, 40, 0, 3, 1] },
          { code: 113, indent: 2, parameters: [] },
          { code: 412, indent: 1, parameters: [] },
          { code: 413, indent: 0, parameters: [] },
          { code: 0, indent: 0, parameters: [] }
        ];
        $gameMap._interpreter.setup(nestedList, 20);
      })();
    )JS", "<wave7_nested_converge>", err), err);
    run_raf_step("__stepInterp();");
    TEST_CHECK_MSG(bridge.last_step_perf().interp_spin_yields == 0u,
                   "Converging nested loops must not spin-yield");
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(!$gameMap._interpreter.isRunning() && $gameVariables.value(40) === 3 && $gameVariables.value(42) === 12) ? '1' : '0'",
        res, err), err);
    TEST_CHECK_MSG(res == "1", "Nested loops must run 3*4=12 inner iterations in 1 frame");

    // Nested pure inner spin-wait inside outer loop
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        $gameSwitches.setValue(60, false);
        $gameSwitches.setValue(61, false);
        var nestedSpin = [
          { code: 112, indent: 0, parameters: [] },             // [0] outer 112
          { code: 112, indent: 1, parameters: [] },             // [1] inner 112
          { code: 111, indent: 2, parameters: [0, 60, 0] },     // [2] If Sw[60] == ON
          { code: 113, indent: 3, parameters: [] },             // [3]   Break inner
          { code: 412, indent: 2, parameters: [] },             // [4]
          { code: 413, indent: 1, parameters: [] },             // [5] inner 413
          { code: 121, indent: 1, parameters: [61, 61, 0] },    // [6] Sw[61] = ON
          { code: 113, indent: 1, parameters: [] },             // [7] Break outer
          { code: 413, indent: 0, parameters: [] },             // [8] outer 413
          { code: 0, indent: 0, parameters: [] }
        ];
        $gameMap._interpreter.setup(nestedSpin, 21);
      })();
    )JS", "<wave7_nested_spin>", err), err);
    run_raf_step("__stepInterp();");
    TEST_CHECK_MSG(bridge.last_step_perf().interp_spin_yields == 1u,
                   "Nested pure inner spin-wait must yield in O(1)");
    TEST_CHECK_MSG(bridge.eval_to_string(
        "($gameMap._interpreter._index === 1 && !$gameSwitches.value(61)) ? '1' : '0'", res, err), err);
    TEST_CHECK_MSG(res == "1", "Nested pure inner spin-wait must park at inner 112 (_index=1)");
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches.setValue(60, true);", "<sw60>", err), err);
    run_raf_step("__stepInterp();");
    TEST_CHECK_MSG(bridge.last_step_perf().interp_spin_yields == 0u,
                   "Resolved nested spin-wait must finish with 0 spin yields");
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(!$gameMap._interpreter.isRunning() && $gameSwitches.value(61)) ? '1' : '0'", res, err), err);
    TEST_CHECK_MSG(res == "1", "Outer loop must complete after inner loop breaks");

    // O(1) JS command413 fallback & unmatched 413 safety
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        var gi = new Game_Interpreter(0);
        var list = [
          { code: 112, indent: 0, parameters: [] },
          { code: 0, indent: 1, parameters: [] },
          { code: 413, indent: 0, parameters: [] }
        ];
        gi.setup(list, 1);
        gi._index = 2;
        gi._indent = 0;
        var ok1 = gi.command413() && gi._index === 0;
        // Unmatched 413 at index 0 must not crash or loop forever
        var badList = [{ code: 413, indent: 0, parameters: [] }];
        gi.setup(badList, 2);
        gi._index = 0;
        gi._indent = 0;
        var ok2 = gi.command413();
        return (ok1 && ok2) ? '1' : '0';
      })()
    )JS", res, err), err);
    TEST_CHECK_MSG(res == "1", "O(1) JS command413 & unmatched 413 fallback check failed");

    // -------------------------------------------------------------------------
    // 4. Interpreter chain walk (ev / ce / depth) + screen_brightness + is_blackout_event_loading
    // -------------------------------------------------------------------------
    MvUiInputState ui{};
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.active_event_id == 0 && ui.active_common_event_id == 0 && ui.interp_depth == 0u,
                   "Idle map must report ev=0, ce=0, depth=0");
    TEST_CHECK_MSG(ui.screen_brightness == 255u && !ui.is_blackout_event_loading,
                   "Lit idle map must report brightness=255 and is_blackout_event_loading=false");

    // Setup EV78 -> CE450 (inline 117) -> CE119 (wait(10)) AND verify non-enumerable _winterCeId
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        $dataCommonEvents[119] = {
          id: 119,
          list: [
            { code: 230, indent: 0, parameters: [10] },
            { code: 0, indent: 0, parameters: [] }
          ]
        };
        $dataCommonEvents[450] = {
          id: 450,
          list: [
            { code: 117, indent: 0, parameters: [119] },
            { code: 0, indent: 0, parameters: [] }
          ]
        };
        var evList = [
          { code: 117, indent: 0, parameters: [450] },
          { code: 0, indent: 0, parameters: [] }
        ];
        $gameMap._interpreter.setup(evList, 78);
        Graphics.frameCount++;
        $gameMap._interpreter.update();
      })();
    )JS", "<wave7_ce_chain>", err), err);

    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.active_event_id == 78, "Expected active_event_id == 78");
    TEST_CHECK_MSG(ui.active_common_event_id == 119, "Expected deepest active_common_event_id == 119");
    TEST_CHECK_MSG(ui.interp_depth == 3u, "Expected interp_depth == 3 (EV78 -> CE450 -> CE119)");
    TEST_CHECK_MSG(!ui.is_blackout_event_loading,
                   "Lit screen (brightness=255, fadeDuration=0) must have is_blackout_event_loading == false");

    // Verify `_winterCeId` is non-enumerable so JsonEx.stringify save files stay 100% vanilla!
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(Object.keys($gameMap._interpreter).indexOf('_winterCeId') === -1 && "
        "Object.keys($gameMap._interpreter._childInterpreter).indexOf('_winterCeId') === -1 && "
        "$gameMap._interpreter._childInterpreter._winterCeId === 450 && "
        "$gameMap._interpreter._childInterpreter._childInterpreter._winterCeId === 119) ? '1' : '0'",
        res, err), err);
    TEST_CHECK_MSG(res == "1", "_winterCeId must be stamped accurately and kept non-enumerable");

    // Verify direct command117() fallback path also stamps _winterCeId & clear() resets it to 0
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        var gi = new Game_Interpreter(0);
        gi.setup([{ code: 117, indent: 0, parameters: [119] }], 5);
        gi._params = [119];
        gi.command117();
        var stamped = (gi._childInterpreter && gi._childInterpreter._winterCeId === 119);
        gi._childInterpreter.clear();
        var cleared = (gi._childInterpreter._winterCeId === 0);
        return (stamped && cleared) ? '1' : '0';
      })()
    )JS", res, err), err);
    TEST_CHECK_MSG(res == "1", "Direct command117() must stamp _winterCeId and clear() must reset to 0");

    // Blackout event loading (brightness = 0, event running, NO message, NO choice) -> TRUE!
    TEST_CHECK_MSG(bridge.eval_code("$gameScreen._brightness = 0;", "<br0>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.screen_brightness == 0u && ui.is_screen_fading && ui.is_blackout_event_loading,
                   "Blackout non-interactive event must set is_blackout_event_loading == true");

    // Brightness clamping edge checks (-20 -> 0, 128 -> 128, 300 -> 255)
    TEST_CHECK_MSG(bridge.eval_code("$gameScreen._brightness = -20;", "<br_neg>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.screen_brightness == 0u, "Negative brightness must clamp to 0");
    TEST_CHECK_MSG(bridge.eval_code("$gameScreen._brightness = 128;", "<br_128>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.screen_brightness == 128u && ui.is_blackout_event_loading,
                   "Mid-fade brightness 128 (<245) must keep is_blackout_event_loading == true");
    TEST_CHECK_MSG(bridge.eval_code("$gameScreen._brightness = 300;", "<br_300>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.screen_brightness == 255u && !ui.is_blackout_event_loading,
                   "Brightness >255 must clamp to 255 and clear is_blackout_event_loading");

    // Interactive blackout DIALOGUE -> is_blackout_event_loading MUST be FALSE!
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameScreen._brightness = 0; $gameMessage._texts = ['blackout dialogue'];",
        "<blackout_dlg>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_message_busy && !ui.is_blackout_event_loading,
                   "Interactive blackout dialogue must keep is_blackout_event_loading == false");

    // Interactive blackout CHOICE window -> is_blackout_event_loading MUST be FALSE!
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameMessage._texts = [];"
        "SceneManager._scene._windowLayer.children = [{ visible: true, openness: 255, active: true, maxItems: function(){ return 2; } }];",
        "<blackout_choice>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_choice_or_menu && !ui.is_blackout_event_loading,
                   "Interactive blackout choice menu must keep is_blackout_event_loading == false");

    // Non-map scene (Scene_Save) -> is_blackout_event_loading MUST be FALSE!
    TEST_CHECK_MSG(bridge.eval_code(
        "SceneManager._scene._windowLayer.children = [];"
        "SceneManager._scene = new Scene_Save();"
        "SceneManager._scene._fadeDuration = 10;",
        "<non_map_scene>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_map_scene && !ui.is_blackout_event_loading,
                   "Non-map scene must report is_blackout_event_loading == false");

    // Restore Scene_Map & clear interpreter
    TEST_CHECK_MSG(bridge.eval_code(
        "SceneManager._scene = new Scene_Map(); $gameScreen._brightness = 255; $gameMap._interpreter.clear();",
        "<restore_map>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.active_event_id == 0 && ui.active_common_event_id == 0 && ui.interp_depth == 0u,
                   "Cleared interpreter must reset ev=0, ce=0, depth=0");

    // -------------------------------------------------------------------------
    // 5. Sw[1160] = false on Map010 triggers _winterPrewarmMap10HouseSlots()
    // -------------------------------------------------------------------------
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        globalThis.__housePrewarmCalls = 0;
        $gameMap._mapId = 10;
        $gameSwitches.setValue(1160, true);   // turning ON must NOT trigger
        var afterOn = globalThis.__housePrewarmCalls;
        $gameSwitches.setValue(1160, false);  // turning OFF on Map010 MUST trigger
        var afterOff = globalThis.__housePrewarmCalls;
        $gameSwitches.setValue(1160, false);  // unchanged false must NOT re-trigger
        var afterSame = globalThis.__housePrewarmCalls;
        $gameMap._mapId = 39;
        $gameSwitches.setValue(1160, true);
        $gameSwitches.setValue(1160, false);  // turning OFF on Map039 must NOT trigger
        var afterOtherMap = globalThis.__housePrewarmCalls;
        $gameMap._mapId = 10;
        return (afterOn === 0 && afterOff === 1 && afterSame === 1 && afterOtherMap === 1) ? '1' : '0';
      })()
    )JS", res, err), err);
    TEST_CHECK_MSG(res == "1", "Sw[1160]=OFF house-slot prewarm re-trigger guard failed");

    // -------------------------------------------------------------------------
    // 6. JS_SetGCHook (gc_count, gc_us, gc_max_us) + boost_scope_cb ('G' & 'S')
    // -------------------------------------------------------------------------
    boost_events.clear();
    // Run GC inside a clean step_frame (first build some cyclic garbage so GC does real work)
    TEST_CHECK_MSG(bridge.eval_code(
        "(function(){ for (var i = 0; i < 2000; i++) { var a = {}; var b = { a: a }; a.b = b; } })();",
        "<wave7_gc_garbage>", err), err);
    bridge.step_frame(1.0 / 60.0);
    TEST_CHECK_MSG(bridge.last_step_perf().gc_count == 0u && bridge.last_step_perf().gc_us == 0u,
                   "Idle step_frame without GC must report gc_count=0, gc_us=0");

    boost_events.clear();
    JS_RunGC(bridge.runtime());
    TEST_CHECK_MSG(bridge.last_step_perf().gc_count == 1u, "JS_RunGC must increment gc_count to 1");
    TEST_CHECK_MSG(bridge.last_step_perf().gc_max_us == bridge.last_step_perf().gc_us,
                   "Single GC must have gc_max_us == gc_us");
    TEST_CHECK_MSG(boost_events.size() == 2u &&
                       boost_events[0] == std::make_pair(true, 'G') &&
                       boost_events[1] == std::make_pair(false, 'G'),
                   "JS_RunGC must invoke boost_scope_cb(true,'G') and (false,'G') strictly 1:1");

    // Run a 2nd GC in the same step stats window to check accumulation + max
    JS_RunGC(bridge.runtime());
    TEST_CHECK_MSG(bridge.last_step_perf().gc_count == 2u, "2nd JS_RunGC must accumulate gc_count=2");
    TEST_CHECK_MSG(bridge.last_step_perf().gc_max_us <= bridge.last_step_perf().gc_us,
                   "gc_max_us must be <= total gc_us");

    // Test DataManager save/load boost scope ('S'), including exception safety via finally!
    boost_events.clear();
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        var sOk = DataManager.saveGameWithoutRescue(1);
        var lOk = DataManager.loadGameWithoutRescue(1);
        var threwSave = false;
        try { DataManager.saveGameWithoutRescue(99); } catch (e) { threwSave = true; }
        var threwLoad = false;
        try { DataManager.loadGameWithoutRescue(99); } catch (e) { threwLoad = true; }
        return (sOk && lOk && threwSave && threwLoad) ? '1' : '0';
      })()
    )JS", res, err), err);
    TEST_CHECK_MSG(res == "1", "DataManager save/load boost wrapper calls failed");
    TEST_CHECK_MSG(boost_events.size() == 8u,
                   "4 save/load calls (2 ok + 2 throwing) must emit exactly 8 paired 'S' events");
    for (std::size_t i = 0; i < 4u; ++i) {
        TEST_CHECK_MSG(boost_events[i * 2u] == std::make_pair(true, 'S') &&
                           boost_events[i * 2u + 1u] == std::make_pair(false, 'S'),
                       "Each save/load scope must pair (true,'S') -> (false,'S') even on throw");
    }

    // Verify shutdown() clears JS_SetGCHook BEFORE JS_FreeRuntime (zero teardown callback!)
    boost_events.clear();
    TEST_CHECK_MSG(bridge.js_error_count() == 0u, bridge.last_error());
    bridge.shutdown();
    TEST_CHECK_MSG(boost_events.empty(),
                   "MvPixiBridge::shutdown() must clear JS_SetGCHook before JS_FreeRuntime");
    std::printf("[TEST] Wave 7 GC hook, boost_scope_cb ('G'/'S'), pure spin-wait 112..413 O(1) yield & telemetry OK\n");
}

void test_mv_parity_audit_fixes_unit() {
    std::printf("[TEST] MV Parity Audit (#185/#186) P0/P1/P2 unit regressions...\n");

    // -------------------------------------------------------------------------
    // A. MvCanvas2D fast bilinear premultiplied-alpha RGB (P2-2 #186)
    // -------------------------------------------------------------------------
    {
        MvFontRegistry fonts;
        TEST_CHECK(fonts.init({}, {}));
        std::uint64_t epoch = 1u;
        MvCanvas2D src(1u, 2, 1, &fonts, &epoch);
        // Pixel (0,0) = opaque white (255,255,255,255); Pixel (1,0) = transparent black (0,0,0,0)
        const std::uint8_t src_px[8] = {255u, 255u, 255u, 255u, 0u, 0u, 0u, 0u};
        src.put_image_data(0, 0, 2, 1, src_px);

        MvCanvas2D dst(2u, 4, 1, &fonts, &epoch);
        // Fast bilinear path: smooth=true, SourceOver, global_alpha=1.0, identity transform
        dst.draw_image(src, 0.0f, 0.0f, 2.0f, 1.0f, 0.0f, 0.0f, 4.0f, 1.0f, true);
        // Check interior blended pixels (1,0) and (2,0): must have RGB=255 (ZERO dark black fringing!)
        const std::uint8_t* p1 = dst.pixels().data() + 1u * 4u;
        const std::uint8_t* p2 = dst.pixels().data() + 2u * 4u;
        TEST_CHECK_MSG(p1[3] > 100u && p1[3] < 255u && p1[0] == 255u && p1[1] == 255u && p1[2] == 255u,
                       "Fast bilinear must premultiply RGB across transparent neighbors (pixel 1)");
        TEST_CHECK_MSG(p2[3] > 20u && p2[3] < 160u && p2[0] == 255u && p2[1] == 255u && p2[2] == 255u,
                       "Fast bilinear must premultiply RGB across transparent neighbors (pixel 2)");
        fonts.shutdown();
    }

    // -------------------------------------------------------------------------
    // B. QuickJS DOM / Canvas WeakRef cycle-free immediate destroy + imageSmoothingEnabled save/restore
    // -------------------------------------------------------------------------
    TempDir tmp;
    write_bytes(tmp.path / "data" / "System.json",
                R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})");
    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK_MSG(vfs.mount(tmp.path.string(), err), err);

    HeadlessAudioSink audio;
    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;
    cfg.audio = &audio;
    cfg.full_ram_mode = true;

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    {
        std::vector<SurfaceId> drained;
        bridge.take_destroyed_surfaces(drained);
        const std::size_t base_live = bridge.live_surface_count();
        std::string res;
        TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
          (function() {
            var c = document.createElement('canvas');
            c.width = 48; c.height = 24;
            var ctx = c.getContext('2d');
            var refOk = (ctx.canvas === c);
            ctx.imageSmoothingEnabled = true;
            ctx.save();
            ctx.imageSmoothingEnabled = false;
            var midSmooth = ctx.imageSmoothingEnabled;
            ctx.restore();
            var restoredSmooth = ctx.imageSmoothingEnabled;
            c = null;
            ctx = null;
            return (refOk && midSmooth === false && restoredSmooth === true) ? '1' : '0';
          })()
        )JS", res, err), err);
        TEST_CHECK_MSG(res == "1", "Canvas WeakRef getter or save/restore imageSmoothingEnabled failed");
        // WITHOUT calling JS_RunGC, live_surface_count must immediately return to base_live!
        TEST_CHECK_MSG(bridge.live_surface_count() == base_live,
                       "HTMLCanvasElement <-> CanvasRenderingContext2D cycle must be broken (immediate destroy without JS_RunGC)");
        bridge.take_destroyed_surfaces(drained);
        TEST_CHECK_MSG(drained.size() == 1u && drained[0] != 0u,
                       "Destroyed surface ID must be queued immediately in take_destroyed_surfaces()");
        bridge.take_destroyed_surfaces(drained);
        TEST_CHECK_MSG(drained.empty(), "Second take_destroyed_surfaces() must be empty (no duplicates)");
    }

    // -------------------------------------------------------------------------
    // C. Interpreter & Non-Interpreter Post-Hook Parity Suite (#185 + #186)
    // -------------------------------------------------------------------------
    const char* setup_js = R"JS(
      (function() {
        globalThis.__winterPluginsLoaded = true;
        globalThis.Utils = {
          isNwjs: function() { return false; },
          isMobileDevice: function() { return false; },
          isMobileSafari: function() { return false; },
          isAndroidChrome: function() { return false; },
          isOptionValid: function() { return false; }
        };
        globalThis.Decrypter = { hasEncryptedImages: false, hasEncryptedAudio: false, checkImgIgnore: function() { return true; } };
        globalThis.Graphics = { _width: 745, _height: 400, frameCount: 1 };
        globalThis.Input = { clear: function() {} };
        globalThis.TouchInput = { clear: function() {}, isTriggered: function() { return false; }, isPressed: function() { return false; }, isCancelled: function() { return false; }, mouseX: 0, mouseY: 0, wheelY: 0 };
        globalThis.Bitmap = function(w, h) { this.width = w || 1; this.height = h || 1; this._ready = true; };
        Bitmap.prototype.isReady = function() { return !!this._ready; };
        globalThis.Sprite = function() { this.children = []; this.anchor = { x: 0, y: 0 }; this.scale = { x: 1, y: 1 }; this.pivot = { x: 0, y: 0 }; this.position = { x: 0, y: 0 }; this.worldTransform = new PIXI.Matrix(); };
        Sprite.prototype.update = function() {};
        Sprite.prototype.setColorTone = function(t) { this._colorTone = t.slice(); this._hasToneOrBlend = (t[0]||t[1]||t[2]||t[3]) !== 0; };
        Sprite.prototype.setFrame = function(x, y, w, h) { this._lastFrame = [x, y, w, h]; };
        globalThis.Window = function() { this._width = 10.2; this._height = 20.4; this._openness = 255; this.visible = true; };
        Window.prototype._roundWhUp = function() { this._width = Math.ceil(this._width); this._height = Math.ceil(this._height); };
        Window.prototype._refreshAllParts = function() { this._roundWhUp(); };
        Window.prototype._refreshBack = function() {};
        Window.prototype._refreshFrame = function() {};
        Window.prototype.updateTransform = function() {};
        globalThis.WindowLayer = function() { this.children = []; };
        WindowLayer.prototype.initialize = function() {};
        globalThis.WebAudio = function(url) {
          this._url = url; this._handle = null; this._volume = 1; this._pitch = 1; this._pan = 0;
          this._loadListeners = []; this._stopListeners = [];
        };
        globalThis.AudioManager = {};
        globalThis.Scene_Battle = function() {};
        globalThis.Scene_Base = function() {};
        globalThis.Game_Message = function() {};
        Game_Message.prototype.add = function() {};
        globalThis.Window_Base = function() {};
        Window_Base.prototype = {};
        globalThis.Window_Message = function() {};
        Window_Message.prototype = {};

        globalThis.$dataSystem = {
          switches: new Array(200).fill(''),
          variables: new Array(200).fill(''),
          terms: { basic: [], commands: [], messages: {} },
          skillTypes: []
        };
        globalThis.$dataClasses = [null, { id: 1 }, { id: 2 }];
        globalThis.$dataWeapons = [null, { id: 1 }, { id: 2 }];
        globalThis.$dataArmors = [null, { id: 1 }, { id: 2 }, { id: 3 }];
        globalThis.$dataCommonEvents = [null];
        globalThis.$dataMap = { events: [] };

        globalThis.Game_Switches = function() { this._data = []; };
        Game_Switches.prototype.clear = function() { this._data = []; };
        Game_Switches.prototype.value = function(id) { return !!this._data[id]; };
        Game_Switches.prototype.setValue = function(id, v) { this._data[id] = !!v; this.onChange(); };
        Game_Switches.prototype.onChange = function() { if (globalThis.$gameMap && $gameMap.requestRefresh) $gameMap.requestRefresh(); };

        globalThis.Game_Variables = function() { this._data = []; };
        Game_Variables.prototype.clear = function() { this._data = []; };
        Game_Variables.prototype.value = function(id) { return this._data[id] || 0; };
        Game_Variables.prototype.setValue = function(id, v) { this._data[id] = v; this.onChange(); };
        Game_Variables.prototype.onChange = function() { if (globalThis.$gameMap && $gameMap.requestRefresh) $gameMap.requestRefresh(); };

        globalThis.__mockActor = {
          _name: 'Hero',
          name: function() { return this._name; },
          isClass: function(c) { return c && c.id === 1; },
          hasSkill: function(id) { return id === 10; },
          hasWeapon: function(w) { return !!(w && w.id === 2); },
          hasArmor: function(a) { return !!(a && a.id === 3); },
          isStateAffected: function(id) { return id === 4; }
        };
        globalThis.$gameActors = { actor: function(id) { return id === 1 ? globalThis.__mockActor : null; } };
        globalThis.$gameParty = {
          inBattle: function() { return false; },
          members: function() { return [globalThis.__mockActor]; }
        };

        globalThis.__yanflyErrors = [];
        globalThis.Yanfly = {
          Util: {
            displayError: function(e, code, msg) {
              globalThis.__yanflyErrors.push(msg + '|' + String(code || '').trim());
            }
          }
        };

        globalThis.__pcFallbackLog = [];
        globalThis.__dtextPluginCmdCalls = 0;
        globalThis.__cmd355OrigCalls = [];

        globalThis.Game_Interpreter = function(depth) {
          this._depth = depth || 0;
          this.clear();
          this._branch = {};
          this._params = [];
          this._indent = 0;
          this._frameCount = 0;
          this._freezeChecker = 0;
          this._windowId = 0;
          this._paSoundFrame = 0;
          this._callingSelectedEvent = false;
          this._setupFromPicture = false;
        };
        Game_Interpreter.prototype.clear = function() {
          this._mapId = 0; this._eventId = 0; this._list = null; this._index = 0;
          this._waitCount = 0; this._waitMode = ''; this._childInterpreter = null;
        };
        Game_Interpreter.prototype.setup = function(list, eventId) {
          this.clear(); this._mapId = $gameMap.mapId(); this._eventId = eventId || 0; this._list = list;
        };
        Game_Interpreter.prototype.isOnCurrentMap = function() { return this._mapId === $gameMap.mapId(); };
        Game_Interpreter.prototype.isRunning = function() { return !!this._list; };
        Game_Interpreter.prototype.currentCommand = function() { return this._list ? this._list[this._index] : null; };
        Game_Interpreter.prototype.nextEventCode = function() {
          var c = this._list ? this._list[this._index + 1] : null; return c ? c.code : 0;
        };
        Game_Interpreter.prototype.terminate = function() { this._list = null; };
        Game_Interpreter.prototype.updateChild = function() {
          if (this._childInterpreter) {
            this._childInterpreter.update();
            if (this._childInterpreter.isRunning()) return true;
            this._childInterpreter = null;
          }
          return false;
        };
        Game_Interpreter.prototype.updateWaitMode = function() { return !!this._waitMode; };
        Game_Interpreter.prototype.skipBranch = function() {
          while (this._index + 1 < this._list.length && this._list[this._index + 1].indent > this._indent) {
            this._index++;
          }
        };
        Game_Interpreter.prototype.jumpTo = function(index) {
          var lastIndex = this._index;
          var startIndex = Math.min(index, lastIndex);
          var endIndex = Math.max(index, lastIndex);
          var indent = this._indent;
          for (var i = startIndex; i <= endIndex; i++) {
            var newIndent = this._list[i].indent;
            if (newIndent !== indent) {
              this._branch[indent] = null;
              indent = newIndent;
            }
          }
          this._index = index;
        };
        Game_Interpreter.prototype.command111 = function() { return true; };
        Game_Interpreter.prototype.command119 = function() { return true; };
        Game_Interpreter.prototype.command122 = function() { return true; };
        Game_Interpreter.prototype.operateVariable = function(varId, opType, value) {
          var cur = $gameVariables.value(varId);
          if (opType === 0) $gameVariables.setValue(varId, value);
          else if (opType === 1) $gameVariables.setValue(varId, cur + value);
        };
        Game_Interpreter.prototype.command230 = function() { this._waitCount = this._params[0]; return true; };
        Game_Interpreter.prototype.command234 = function() { $gameScreen.tintPicture(this._params[0], this._params[1], this._params[2]); return true; };
        Game_Interpreter.prototype.command235 = function() { $gameScreen.erasePicture(this._params[0]); return true; };
        Game_Interpreter.prototype.command355 = function() {
          var s = this.currentCommand().parameters[0] + '\n';
          while (this.nextEventCode() === 655) {
            this._index++;
            s += this.currentCommand().parameters[0] + '\n';
          }
          globalThis.__cmd355OrigCalls.push(s.trim());
          return true;
        };
        Game_Interpreter.prototype.pluginCommandDTextPicture = function(cmd, args) {
          globalThis.__dtextPluginCmdCalls++;
          if (cmd === 'D_TEXT') {
            $gameScreen.dTextValue = 'FALLBACK:' + args.join(' ');
          }
        };
        Game_Interpreter.prototype.pluginCommand = function(cmd, args) {
          globalThis.__pcFallbackLog.push(cmd);
          if (cmd === 'REPLACE_LIST') {
            this.setup([{ code: 122, indent: 0, parameters: [77, 77, 0, 0, 888] }, { code: 0, indent: 0, parameters: [] }], 0);
          }
        };
        Game_Interpreter.prototype.executeCommand = function() {
          var cmd = this.currentCommand();
          if (cmd) {
            this._params = cmd.parameters;
            this._indent = cmd.indent;
            var fn = 'command' + cmd.code;
            if (typeof this[fn] === 'function') {
              if (!this[fn]()) return false;
            }
            this._index++;
          } else {
            this.terminate();
          }
          return true;
        };
        Game_Interpreter.prototype.update = function() {};

        globalThis.Game_Picture = function() {
          this._name = ''; this._origin = 0; this._x = 0; this._y = 0;
          this._scaleX = 100; this._scaleY = 100; this._opacity = 255; this._blendMode = 0;
          this._duration = 0; this._toneDuration = 0; this._rotationSpeed = 0; this._angle = 0;
          this._tone = null; this._animationFlg = false; this._shake = 0; this._shakeDuration = 0;
          this._spinDuration = 0; this._cellNumber = 1; this._direction = ''; this.cell = 0;
          this.dTextInfo = null;
        };
        Game_Picture.prototype.show = function(name, origin, x, y, sx, sy, op, bm) {
          if ($gameScreen.dPictureFileName != null) {
            name = $gameScreen.dPictureFileName;
            $gameScreen.dPictureFileName = null;
            this.dTextInfo = null;
          } else if ($gameScreen.isSettingDText() && !name) {
            name = 'raw_dtext';
            this.dTextInfo = $gameScreen.getDTextPictureInfo();
            $gameScreen.clearDTextPicture();
          } else {
            this.dTextInfo = null;
          }
          this._name = name; this._origin = origin; this._x = x; this._y = y;
          this._scaleX = sx; this._scaleY = sy; this._opacity = op; this._blendMode = bm;
          this._spinDuration = 0;
        };
        Game_Picture.prototype.cellNumber = function() { return this._cellNumber; };
        Game_Picture.prototype.direction = function() { return this._direction; };
        Game_Picture.prototype.tint = function(t) { this._tone = t.slice(); };

        globalThis.__showPictureBaseCalls = 0;
        globalThis.__tintAllCalls = 0;
        globalThis.__eraseAllCalls = 0;
        globalThis.Game_Screen = function() {
          this._brightness = 255; this._shake = 0; this._pictures = [];
          this._pictureCidArray = []; this._pictureDidArray = [];
          this._pictureTargetAll = 0; this.dPictureFileName = null;
          this.clearDTextPicture();
        };
        Game_Screen.prototype.realPictureId = function(id) { return id; };
        Game_Screen.prototype.maxPictures = function() { return 100; };
        Game_Screen.prototype.picture = function(id) { return this._pictures[id]; };
        Game_Screen.prototype.clearDTextPicture = function() {
          this.dTextValue = null; this.dTextOriginal = null; this.dTextRealTime = null;
          this.dTextSize = 0; this.dTextAlign = 0; this.dTextBackColor = null;
          this.dTextFont = null; this.dUsingVariables = null; this.dWindowFrame = null;
        };
        Game_Screen.prototype.isSettingDText = function() { return !!this.dTextValue; };
        Game_Screen.prototype.getDTextPictureInfo = function() {
          return {
            value: this.dTextValue, size: this.dTextSize || 0, align: this.dTextAlign || 0,
            color: this.dTextBackColor, font: this.dTextFont, usingVariables: this.dUsingVariables,
            realTime: this.dTextRealTime, originalValue: this.dTextOriginal, windowFrame: this.dWindowFrame
          };
        };
        Game_Screen.prototype.showPicture = function(pid, name, o, x, y, sx, sy, op, bm) {
          globalThis.__showPictureBaseCalls++;
          var pic = new Game_Picture();
          pic.show(name, o, x, y, sx, sy, op, bm);
          this._pictures[pid] = pic;
        };
        Game_Screen.prototype.tintPicture = function(pid, tone, dur) {
          if (this._pictureTargetAll > 0) {
            globalThis.__tintAllCalls++;
            this._pictureTargetAll = 0;
            return;
          }
          var p = this.picture(pid); if (p) p.tint(tone, dur);
        };
        Game_Screen.prototype.erasePicture = function(pid) {
          if (this._pictureTargetAll > 0) {
            globalThis.__eraseAllCalls++;
            this._pictureTargetAll = 0;
            return;
          }
          this._pictures[pid] = null;
        };

        globalThis.Sprite_Picture = function(pid) {
          Sprite.call(this);
          this._pictureId = pid;
          this._pictureName = '';
          this.bitmap = null;
          this._bitmaps = null;
          this._prevSprite = { visible: false, bitmap: null };
        };
        Sprite_Picture.prototype = Object.create(Sprite.prototype);
        Sprite_Picture.prototype.isTouchable = function() { return true; };
        Sprite_Picture.prototype.picture = function() { return $gameScreen.picture(this._pictureId); };
        Sprite_Picture.prototype.loadBitmap = function() {
          this.bitmap = new Bitmap(100, 80);
        };
        Sprite_Picture.prototype.loadAnimationBitmap = function() {};
        Sprite_Picture.prototype.isBitmapReady = function() { return !!(this.bitmap && this.bitmap.isReady()); };
        Sprite_Picture.prototype.updateAnimationFrame = function(sprite, cellCount) {
          var pic = this.picture();
          if (pic.direction() === '縦') {
            var h = sprite.bitmap.height / pic.cellNumber();
            sprite.setFrame(0, cellCount * h, sprite.bitmap.width, h);
          } else {
            sprite.setFrame(0, 0, sprite.bitmap.width, sprite.bitmap.height);
          }
        };
        Sprite_Picture.prototype.update = function() {};

        globalThis.SpriteWeatherEX = function(id) {
          this._id = id;
          this.rotation = 0; this.scale = { x: 1, y: 1 }; this.pivot = { x: 0, y: 0 };
          this.position = { x: 0, y: 0 }; this.alpha = 1; this.visible = true; this.parent = null;
          this._cam = [0, 0]; this._screenRX = 745; this._screenRY = 400; this._imgChecked = true;
          this._sprites = [{
            visible: true, worldVisible: true, _frames: [0,0,0,0], _ani: [0,0,0,0,0,0,0,0],
            _realX: 100, _realY: 100, _sx: 1, _sy: 1, _rt: 0, _op: 0, opacity: 255, alpha: 1,
            rotation: 0, scale: { x: 1, y: 1 }, position: { x: 100, y: 100 },
            _texture: { _frame: { width: 8, height: 8 } }, worldTransform: new PIXI.Matrix()
          }];
        };
        SpriteWeatherEX.prototype.update = function() {};
        SpriteWeatherEX.prototype.refreshWeather = function() {};

        globalThis.Game_CharacterBase = function() {};
        globalThis.Game_Character = function() {};
        globalThis.Game_Event = function(id) {
          this._eventId = id; this._pageIndex = 0; this._refreshCount = 0;
        };
        Game_Event.prototype.event = function() {
          return { pages: [{ conditions: { switch1Valid: true, switch1Id: 5 } }] };
        };
        Game_Event.prototype.refresh = function() { this._refreshCount++; };
        Game_Event.prototype.erase = function() {};
        Game_Event.prototype.isTile = function() { return false; };

        globalThis.Game_Map = function() {
          this._mapId = 10; this._displayX = 0; this._displayY = 0;
          this._events = [null, new Game_Event(1), new Game_Event(2)];
          this._commonEvents = [{ _commonEventId: 1, _refreshCount: 0, event: function(){ return { switchId: 9 }; }, refresh: function(){ this._refreshCount++; } }];
          this._interpreter = new Game_Interpreter(0);
          this._needsRefresh = false;
        };
        Game_Map.prototype.mapId = function() { return this._mapId; };
        Game_Map.prototype.tileWidth = function() { return 48; };
        Game_Map.prototype.tileHeight = function() { return 48; };
        Game_Map.prototype.setupEvents = function() {};
        Game_Map.prototype.requestRefresh = function() { this._needsRefresh = true; };
        Game_Map.prototype.refresh = function() { this._needsRefresh = false; };
        Game_Map.prototype.isEventRunning = function() { return this._interpreter.isRunning(); };

        globalThis.DataManager = { onLoad: function() {} };
        globalThis.SceneManager = {
          _scene: { constructor: { name: 'Scene_Map' }, _fadeDuration: 0 },
          _nextScene: null,
          _exiting: false,
          isSceneChanging: function() { return this._exiting || !!this._nextScene; }
        };

        globalThis.$gameSwitches = new Game_Switches();
        globalThis.$gameVariables = new Game_Variables();
        globalThis.$gameSystem = { _weatherEX_Data: [{ mode: 9, speed: 100, frames: 1, wait: 0 }] };
        globalThis.$gameScreen = new Game_Screen();
        globalThis.$gameMap = new Game_Map();
        globalThis.$gameMessageEx = {
          _win1: {
            _permitCalls: 0,
            isBusyBase: function() { return false; },
            terminate: function() {},
            permitClose: function() { this._permitCalls++; }
          },
          window: function(id) { return id === 1 ? this._win1 : null; }
        };
      })();
    )JS";
    TEST_CHECK_MSG(bridge.eval_code(setup_js, "<parity_setup>", err), err);
    TEST_CHECK_MSG(bridge.install_mv_post_hooks(err), err);

    std::string out;

    // 1. P0 (#185): code 119 _branch clear on fastStepList, JS fallback, indent >= 31, and direct op=5/6 bitmask
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        function makeBranch119List() {
          return [
            { code: 111, indent: 0, parameters: [1, 1, 0, 99, 0] },   // [0] If Var[1]==99 (FALSE -> _branch[0]=false)
            { code: 118, indent: 1, parameters: ['ESCAPE'] },         // [1] Label 'ESCAPE' (ind=1)
            { code: 122, indent: 1, parameters: [2, 2, 1, 0, 1] },    // [2] Var[2] += 1 (count entries)
            { code: 0,   indent: 1, parameters: [] },                 // [3]
            { code: 411, indent: 0, parameters: [] },                 // [4] Else (only if _branch[0]===false)
            { code: 111, indent: 1, parameters: [1, 3, 0, 0, 2] },    // [5]   If Var[3] <= 0 (TRUE)
            { code: 119, indent: 2, parameters: ['ESCAPE'] },         // [6]     Jump 'ESCAPE' (ind 2 -> 1 crossing 0!)
            { code: 412, indent: 1, parameters: [] },                 // [7]
            { code: 412, indent: 0, parameters: [] },                 // [8]
            { code: 0,   indent: 0, parameters: [] }                  // [9]
          ];
        }
        // (a) C++ fastStepList path
        $gameVariables.setValue(1, 0); $gameVariables.setValue(2, 0); $gameVariables.setValue(3, 0);
        var gi = new Game_Interpreter(0);
        gi.setup(makeBranch119List(), 0);
        Graphics.frameCount++; gi.update();
        var fastYieldOk = gi.isRunning() && gi._branch[0] === null && gi._branch[1] === null && gi._branch[2] === null;
        Graphics.frameCount++; gi.update();
        var fastDoneOk = !gi.isRunning() && $gameVariables.value(2) === 1;

        // (b) JS fallback path (swData === null bypasses fastStepList -> hits JS `else if (code === 119)`)
        $gameVariables.setValue(2, 0);
        var savedSw = $gameSwitches;
        $gameSwitches = { value: function(id){ return savedSw.value(id); }, setValue: function(id, v){ savedSw.setValue(id, v); } };
        var giFb = new Game_Interpreter(0);
        giFb.setup(makeBranch119List(), 0);
        Graphics.frameCount++; giFb.update();
        var fbYieldOk = giFb.isRunning() && giFb._branch[0] === null && giFb._branch[1] === null && giFb._branch[2] === null;
        Graphics.frameCount++; giFb.update();
        var fbDoneOk = !giFb.isRunning() && $gameVariables.value(2) === 1;
        $gameSwitches = savedSw;

        // (c) Indent >= 31 falls back to JS jumpTo (emits op=7 in getListMeta)
        var deepList = [
          { code: 118, indent: 0, parameters: ['TOP'] },
          { code: 122, indent: 0, parameters: [4, 4, 1, 0, 1] },
          { code: 411, indent: 31, parameters: [] },
          { code: 119, indent: 32, parameters: ['TOP'] },
          { code: 0,   indent: 0, parameters: [] }
        ];
        $gameVariables.setValue(4, 0);
        var giDeep = new Game_Interpreter(0);
        giDeep.setup(deepList, 0);
        giDeep._index = 3;
        giDeep._branch[31] = false;
        Graphics.frameCount++; giDeep.update();
        var deepCleared = giDeep.isRunning() && giDeep._index === 1 && giDeep._branch[31] === null && giDeep._branch[32] === null;
        Graphics.frameCount++; giDeep.update();
        var deepDone = !giDeep.isRunning() && $gameVariables.value(4) === 1;

        // (d) Direct W.fastStepList op=6 bitmask clears ONLY set bits
        var br = { 0: false, 1: false, 2: false };
        var opsMask = new Int32Array([6, 0, 2, (1 << 0) | (1 << 2), 0, 0, 0, 0]);
        var retM = __winter.fastStepList(opsMask, 0, 1, [], [], br, 10, 10, null);
        var directMaskOk = (retM === -3 && br[0] === null && br[1] === false && br[2] === null);

        return [fastYieldOk, fastDoneOk, fbYieldOk, fbDoneOk, deepCleared, deepDone, directMaskOk]
          .map(function(x){ return x ? '1' : '0'; }).join('');
      })()
    )JS", out, err), err);
    TEST_CHECK_MSG(out == "1111111", "P0 code 119 _branch clear checks failed: " + out);

    // 2. P1-1 (#185): Actor ak=4/5/6 (hasWeapon / hasArmor / isStateAffected)
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        $gameVariables.setValue(10, 0);
        var gi = new Game_Interpreter(0);
        gi.setup([
          { code: 111, indent: 0, parameters: [4, 1, 4, 2] }, // ak=4 hasWeapon(2) -> TRUE (+1)
          { code: 122, indent: 1, parameters: [10, 10, 1, 0, 1] },
          { code: 412, indent: 0, parameters: [] },
          { code: 111, indent: 0, parameters: [4, 1, 4, 1] }, // ak=4 hasWeapon(1) -> FALSE
          { code: 122, indent: 1, parameters: [10, 10, 1, 0, 100] },
          { code: 412, indent: 0, parameters: [] },
          { code: 111, indent: 0, parameters: [4, 1, 5, 3] }, // ak=5 hasArmor(3) -> TRUE (+2)
          { code: 122, indent: 1, parameters: [10, 10, 1, 0, 2] },
          { code: 412, indent: 0, parameters: [] },
          { code: 111, indent: 0, parameters: [4, 1, 5, 2] }, // ak=5 hasArmor(2) -> FALSE
          { code: 122, indent: 1, parameters: [10, 10, 1, 0, 100] },
          { code: 412, indent: 0, parameters: [] },
          { code: 111, indent: 0, parameters: [4, 1, 6, 4] }, // ak=6 isStateAffected(4) -> TRUE (+4)
          { code: 122, indent: 1, parameters: [10, 10, 1, 0, 4] },
          { code: 412, indent: 0, parameters: [] },
          { code: 111, indent: 0, parameters: [4, 1, 6, 3] }, // ak=6 isStateAffected(3) -> FALSE
          { code: 122, indent: 1, parameters: [10, 10, 1, 0, 100] },
          { code: 412, indent: 0, parameters: [] },
          { code: 0,   indent: 0, parameters: [] }
        ], 0);
        Graphics.frameCount++; gi.update();
        return String($gameVariables.value(10));
      })()
    )JS", out, err), err);
    TEST_CHECK_MSG(out == "7", "P1-1 Actor ak=4/5/6 failed; expected 7, got: " + out);

    // 3. P1-2 (#185): command355 / command111 / command122 Yanfly try/catch + fn===null fallback
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        __yanflyErrors.length = 0;
        __cmd355OrigCalls.length = 0;
        $gameVariables.setValue(11, 99);
        $gameVariables.setValue(12, 0);
        var gi = new Game_Interpreter(0);
        gi.setup([
          { code: 355, indent: 0, parameters: ['(null).boom();'] },          // throws -> caught + displayError
          { code: 355, indent: 0, parameters: ['var 123bad ='] },            // fn===null -> routes to _GI_cmd355 at startIdx
          { code: 655, indent: 0, parameters: ['second_line_655;'] },
          { code: 111, indent: 0, parameters: [12, '(null).condBoom()'] },   // throws -> result=false + displayError
          { code: 122, indent: 1, parameters: [12, 12, 0, 0, 999] },
          { code: 412, indent: 0, parameters: [] },
          { code: 122, indent: 0, parameters: [11, 11, 0, 4, '(null).varBoom()'] }, // throws -> 0 + displayError
          { code: 122, indent: 0, parameters: [12, 12, 0, 0, 42] },
          { code: 0,   indent: 0, parameters: [] }
        ], 0);
        Graphics.frameCount++; gi.update();
        // Also test direct command111() throw resilience
        gi.setup([{ code: 111, indent: 0, parameters: [12, '(null).direct111()'] }, { code: 0, indent: 0, parameters: [] }], 0);
        gi._index = 0; gi._indent = 0; gi._params = [12, '(null).direct111()'];
        var dir111Ok = (gi.command111() === true && gi._branch[0] === false);
        var orig355MultiOk = (__cmd355OrigCalls.length === 1 &&
                              __cmd355OrigCalls[0].indexOf('var 123bad =') === 0 &&
                              __cmd355OrigCalls[0].indexOf('second_line_655;') > 0);
        return [
          $gameVariables.value(11) === 0,
          $gameVariables.value(12) === 42,
          dir111Ok,
          orig355MultiOk,
          __yanflyErrors.length === 4
        ].map(function(x){ return x ? '1' : '0'; }).join('');
      })()
    )JS", out, err), err);
    TEST_CHECK_MSG(out == "11111", "P1-2 YEP try/catch + fn===null fallback failed: " + out);

    // 4. P1-3 (#185): Stale swData/varData reload & .clear() fullRefresh
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        $gameMap.setupEvents();
        $gameMap.refresh(); // clears fullRefresh to false
        $gameSwitches.setValue(5, true);
        $gameVariables.setValue(5, 42);
        $gameVariables.setValue(13, 0);
        var gi = new Game_Interpreter(0);
        gi.setup([
          { code: 355, indent: 0, parameters: ['$gameSwitches.clear();'] },
          { code: 111, indent: 0, parameters: [0, 5, 0] },           // MUST be FALSE (reloaded swData!)
          { code: 122, indent: 1, parameters: [13, 13, 1, 0, 100] },
          { code: 412, indent: 0, parameters: [] },
          { code: 121, indent: 0, parameters: [6, 6, 0] },
          { code: 355, indent: 0, parameters: ['$gameVariables.clear();'] },
          { code: 111, indent: 0, parameters: [1, 5, 0, 0, 0] },     // MUST be TRUE (reloaded varData!)
          { code: 122, indent: 1, parameters: [13, 13, 1, 0, 1] },
          { code: 412, indent: 0, parameters: [] },
          { code: 0,   indent: 0, parameters: [] }
        ], 0);
        Graphics.frameCount++; gi.update();
        var reloadOk = ($gameVariables.value(13) === 1 && $gameSwitches.value(6) === true);

        // Verify .clear() sets fullRefresh so ALL events & parallel CEs refresh!
        $gameMap.refresh();
        var ev1Before = $gameMap._events[1]._refreshCount;
        var ev2Before = $gameMap._events[2]._refreshCount;
        var ce1Before = $gameMap._commonEvents[0]._refreshCount;
        $gameSwitches.clear();
        var needsRefSw = !!$gameMap._needsRefresh;
        $gameMap.refresh();
        var swFullOk = needsRefSw &&
                       $gameMap._events[1]._refreshCount === ev1Before + 1 &&
                       $gameMap._events[2]._refreshCount === ev2Before + 1 &&
                       $gameMap._commonEvents[0]._refreshCount === ce1Before + 1;

        var ev2BeforeV = $gameMap._events[2]._refreshCount;
        var ce1BeforeV = $gameMap._commonEvents[0]._refreshCount;
        $gameVariables.clear();
        var needsRefVar = !!$gameMap._needsRefresh;
        $gameMap.refresh();
        var varFullOk = needsRefVar &&
                        $gameMap._events[2]._refreshCount === ev2BeforeV + 1 &&
                        $gameMap._commonEvents[0]._refreshCount === ce1BeforeV + 1;

        return [reloadOk, swFullOk, varFullOk].map(function(x){ return x ? '1' : '0'; }).join('');
      })()
    )JS", out, err), err);
    TEST_CHECK_MSG(out == "111", "P1-3 swData/varData reload & .clear() fullRefresh failed: " + out);

    // 5. P1-4 (#185): code 117 _childPoolMap full state reset + post-child reload & wait preservation
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        $dataCommonEvents[1] = {
          id: 1,
          list: [
            { code: 355, indent: 0, parameters: [
              'this._branch[0] = false; this._freezeChecker = 50000; this._frameCount = Graphics.frameCount;' +
              'this._windowId = 7; this._paSoundFrame = 4; this._callingSelectedEvent = true;' +
              'this._setupFromPicture = true; this._indent = 9; this._params = [99];'
            ] },
            { code: 0, indent: 0, parameters: [] }
          ]
        };
        globalThis.__ce2Observed = null;
        $dataCommonEvents[2] = {
          id: 2,
          list: [
            { code: 355, indent: 0, parameters: [
              'globalThis.__ce2Observed = {' +
              '  branchEmpty: Object.keys(this._branch).length === 0,' +
              '  freezeLow: this._freezeChecker < 10,' +
              '  winId: this._windowId, pa: this._paSoundFrame,' +
              '  cse: this._callingSelectedEvent, sfp: this._setupFromPicture,' +
              '  ceId: this._winterCeId' +
              '};'
            ] },
            { code: 0, indent: 0, parameters: [] }
          ]
        };
        $dataCommonEvents[3] = {
          id: 3,
          list: [
            { code: 355, indent: 0, parameters: ['$gameSwitches.clear(); globalThis.__parentGi._waitCount = 2;'] },
            { code: 0, indent: 0, parameters: [] }
          ]
        };
        var gi = new Game_Interpreter(0);
        globalThis.__parentGi = gi;
        gi.setup([
          { code: 117, indent: 0, parameters: [1] },
          { code: 117, indent: 0, parameters: [2] },
          { code: 117, indent: 0, parameters: [3] } // final command (no trailing code 0) sets parent _waitCount=2!
        ], 0);
        Graphics.frameCount++; gi.update();
        var o = globalThis.__ce2Observed;
        var poolResetOk = !!(o && o.branchEmpty && o.freezeLow && o.winId === 0 && o.pa === 0 &&
                             o.cse === false && o.sfp === false && o.ceId === 2);
        // After CE 3 set _waitCount=2 on last command: outer loop decrements 2->1, MUST NOT terminate yet!
        var waitPreservedOk = gi.isRunning() && gi._waitCount === 1;
        Graphics.frameCount++; gi.update(); // 1 -> 0
        var stillRunning = gi.isRunning() && gi._waitCount === 0;
        Graphics.frameCount++; gi.update(); // now terminates cleanly
        var finishedClean = !gi.isRunning();
        return [poolResetOk, waitPreservedOk, stillRunning, finishedClean]
          .map(function(x){ return x ? '1' : '0'; }).join('');
      })()
    )JS", out, err), err);
    TEST_CHECK_MSG(out == "1111", "P1-4 _childPoolMap reset & parent wait/end-of-list failed: " + out);

    // 6. P1-5 (#185): Falsy-to-0 (""/NaN/false) + C++ op=3/4/9/10/13 NaN/non-finite UBSan safety
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        // (a) JS update falsy-to-0 (111 & 122)
        $gameVariables._data[20] = '';
        $gameVariables._data[21] = NaN;
        $gameVariables._data[22] = false;
        $gameVariables._data[23] = 99;
        $gameVariables._data[24] = 99;
        $gameVariables._data[25] = 99;
        $gameVariables._data[26] = 0;
        var gi = new Game_Interpreter(0);
        gi.setup([
          { code: 111, indent: 0, parameters: [1, 20, 0, 0, 0] }, // '' || 0 === 0 -> TRUE (+1)
          { code: 122, indent: 1, parameters: [26, 26, 1, 0, 1] },
          { code: 412, indent: 0, parameters: [] },
          { code: 111, indent: 0, parameters: [1, 21, 0, 0, 0] }, // NaN || 0 === 0 -> TRUE (+2)
          { code: 122, indent: 1, parameters: [26, 26, 1, 0, 2] },
          { code: 412, indent: 0, parameters: [] },
          { code: 111, indent: 0, parameters: [1, 22, 0, 0, 0] }, // false || 0 === 0 -> TRUE (+4)
          { code: 122, indent: 1, parameters: [26, 26, 1, 0, 4] },
          { code: 412, indent: 0, parameters: [] },
          { code: 122, indent: 0, parameters: [23, 23, 0, 1, 20] }, // copy '' -> 0
          { code: 122, indent: 0, parameters: [24, 24, 0, 1, 21] }, // copy NaN -> 0
          { code: 122, indent: 0, parameters: [25, 25, 0, 1, 22] }, // copy false -> 0
          { code: 0,   indent: 0, parameters: [] }
        ], 0);
        Graphics.frameCount++; gi.update();
        var jsFalsyOk = ($gameVariables.value(26) === 7 &&
                         $gameVariables._data[23] === 0 &&
                         $gameVariables._data[24] === 0 &&
                         $gameVariables._data[25] === 0);

        // (b) C++ fastStepList op=3/9/10/13 direct checks
        var vd = new Array(20);
        vd[1] = NaN; vd[2] = null; vd[3] = ''; vd[4] = undefined;
        vd[5] = Infinity; vd[6] = -Infinity; vd[7] = 1e30; vd[8] = 1.5; vd[9] = 5;
        var pics = []; pics[5] = { _name: 'ok' };
        var br = {};
        // op=3: vd[1](NaN->0) == 0 -> TRUE -> idx 1
        var rNanEq0 = __winter.fastStepList(new Int32Array([3, 0, 1, 0, 0, 2, 1, 0]), 0, 1, [], vd, br, 10, 20, pics);
        // op=9: dest NaN/null/'' target=0 MUST stop at idx 0 (NOT skip); dest undefined target=0 DOES skip to idx 1!
        var rDestNan   = __winter.fastStepList(new Int32Array([9, 0, 1, 1, 0, 0, 0, 0]), 0, 1, [], vd, br, 10, 20, pics);
        var rDestNull  = __winter.fastStepList(new Int32Array([9, 0, 2, 2, 0, 0, 0, 0]), 0, 1, [], vd, br, 10, 20, pics);
        var rDestStr   = __winter.fastStepList(new Int32Array([9, 0, 3, 3, 0, 0, 0, 0]), 0, 1, [], vd, br, 10, 20, pics);
        var rDestUndef = __winter.fastStepList(new Int32Array([9, 0, 4, 4, 0, 0, 0, 0]), 0, 1, [], vd, br, 10, 20, pics);
        // op=13: NaN, Inf, -Inf, 1e30, 1.5 all safe (exists=false -> jump to 2); vd[9]=5 -> exists=true -> idx 1
        var op13Safe = true;
        var badIds = [1, 5, 6, 7, 8];
        for (var bi = 0; bi < badIds.length; bi++) {
          var r13 = __winter.fastStepList(new Int32Array([13, 0, badIds[bi], 1, 0, 2, 1, 0]), 0, 1, [], vd, br, 10, 20, pics);
          if (r13 !== 2) op13Safe = false;
        }
        var r13Hit = __winter.fastStepList(new Int32Array([13, 0, 9, 1, 0, 2, 1, 0]), 0, 1, [], vd, br, 10, 20, pics);

        return [jsFalsyOk, rNanEq0 === 1, rDestNan === 0, rDestNull === 0, rDestStr === 0, rDestUndef === 1, op13Safe, r13Hit === 1]
          .map(function(x){ return x ? '1' : '0'; }).join('');
      })()
    )JS", out, err), err);
    TEST_CHECK_MSG(out == "11111111", "P1-5 falsy-to-0 & C++ op=3/9/13 safety failed: " + out);

    // 7. Interpreter P2-1..P2-5 (#185)
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        // P2-1: non-kFast* 111(12) & 122(4) sync _index/_indent/_params & break on wait
        globalThis.__seen111 = null;
        globalThis.__seen122 = null;
        var gi1 = new Game_Interpreter(0);
        gi1.setup([
          { code: 0, indent: 0, parameters: [] },
          { code: 111, indent: 1, parameters: [12, '(globalThis.__seen111 = [this._index, this._indent, this._params[0]], true)'] },
          { code: 122, indent: 2, parameters: [30, 30, 0, 4, '(globalThis.__seen122 = [this._index, this._indent, this._params[3]], this._waitCount = 1, 55)'] },
          { code: 122, indent: 2, parameters: [31, 31, 0, 0, 88] },
          { code: 412, indent: 1, parameters: [] },
          { code: 0, indent: 0, parameters: [] }
        ], 0);
        $gameVariables.setValue(31, 0);
        Graphics.frameCount++; gi1.update();
        var p21Ok = (__seen111 && __seen111[0] === 1 && __seen111[1] === 1 && __seen111[2] === 12 &&
                     __seen122 && __seen122[0] === 2 && __seen122[1] === 2 && __seen122[2] === 4 &&
                     $gameVariables.value(30) === 55 && $gameVariables.value(31) === 0 && gi1.isRunning());

        // P2-2: _pictureTargetAll bypasses op=11 and JS code 234/235 fast paths
        __tintAllCalls = 0; __eraseAllCalls = 0;
        $gameScreen._pictures[1] = new Game_Picture();
        $gameScreen._pictures[1]._tone = [10, 20, 30, 40];
        $gameScreen._pictureTargetAll = 1;
        var gi2 = new Game_Interpreter(0);
        gi2.setup([
          { code: 234, indent: 0, parameters: [1, [10, 20, 30, 40], 0, false] },
          { code: 355, indent: 0, parameters: ['$gameScreen._pictureTargetAll = 1;'] },
          { code: 235, indent: 0, parameters: [99] }, // pic 99 absent, yet _pictureTargetAll must call erasePicture!
          { code: 0, indent: 0, parameters: [] }
        ], 0);
        Graphics.frameCount++; gi2.update();
        var p22Ok = (__tintAllCalls === 1 && __eraseAllCalls === 1);

        // P2-3: ピクチャのボタン化 reaches fallback (not swallowed by PA); EMW idle close doesn't permitClose
        __pcFallbackLog.length = 0;
        $gameMessageEx._win1._permitCalls = 0;
        var gi3 = new Game_Interpreter(0);
        gi3.pluginCommand('ピクチャのボタン化', ['1', '2']);
        gi3.pluginCommand('EMW_メッセージウィンドウ強制終了', ['1']);
        var p23Ok = (__pcFallbackLog.indexOf('ピクチャのボタン化') >= 0 && $gameMessageEx._win1._permitCalls === 0);

        // P2-4: code 356 replacing this._list + SceneManager._exiting guard
        $gameVariables.setValue(77, 0);
        var gi4 = new Game_Interpreter(0);
        gi4.setup([{ code: 356, indent: 0, parameters: ['REPLACE_LIST'] }, { code: 0, indent: 0, parameters: [] }], 0);
        Graphics.frameCount++; gi4.update();
        var listReplacedOk = ($gameVariables.value(77) === 888 && !gi4.isRunning());
        SceneManager._exiting = true;
        $gameVariables.setValue(78, 0);
        var giExit = new Game_Interpreter(0);
        giExit.setup([{ code: 122, indent: 0, parameters: [78, 78, 0, 0, 1] }, { code: 0, indent: 0, parameters: [] }], 0);
        Graphics.frameCount++; giExit.update();
        var exitingGuardedOk = ($gameVariables.value(78) === 0 && giExit.isRunning());
        SceneManager._exiting = false;

        // P2-5: skipBranch() at index 0 on non-111/411 command uses fallback while loop cleanly
        var gi5 = new Game_Interpreter(0);
        gi5.setup([
          { code: 402, indent: 0, parameters: [0, 'Choice'] },
          { code: 122, indent: 1, parameters: [1, 1, 0, 0, 1] },
          { code: 404, indent: 0, parameters: [] }
        ], 0);
        gi5._index = 0; gi5._indent = 0;
        gi5.skipBranch();
        var p25Ok = (gi5._index === 1);

        return [p21Ok, p22Ok, p23Ok, listReplacedOk, exitingGuardedOk, p25Ok]
          .map(function(x){ return x ? '1' : '0'; }).join('');
      })()
    )JS", out, err), err);
    TEST_CHECK_MSG(out == "111111", "Interpreter P2-1..P2-5 checks failed: " + out);

    // 8. Non-Interpreter P1-2, P1-3, P1-4, P1-5 & P2-1, P2-3, P2-7 (#186)
    TEST_CHECK_MSG(bridge.eval_to_string(R"JS(
      (function() {
        // P1-2: Fused Sprite_Picture.update animated -> static same-filename resets frame & hides _prevSprite
        var pic = new Game_Picture();
        pic._name = 'anim_pic'; pic._cellNumber = 4; pic._direction = '縦'; pic.cell = 1;
        $gameScreen._pictures[5] = pic;
        var sp = new Sprite_Picture(5);
        sp._prevSprite.visible = true;
        sp.update();
        var croppedOk = (sp._lastFrame && sp._lastFrame[1] === 20 && sp._lastFrame[3] === 20);
        // Switch same slot to static picture with SAME filename
        pic._cellNumber = 1; pic._direction = '';
        sp.update();
        var staticResetOk = (sp._lastFrame && sp._lastFrame[0] === 0 && sp._lastFrame[1] === 0 &&
                             sp._lastFrame[2] === 100 && sp._lastFrame[3] === 80 &&
                             sp._prevSprite.visible === false);
        // Also test '連番' animated -> static same-filename restores _bitmaps[0]
        var bmp0 = new Bitmap(60, 40), bmp1 = new Bitmap(60, 40);
        sp.bitmap = bmp1; sp._bitmaps = [bmp0, bmp1]; sp._winterWasAnimated = true;
        sp.update();
        var seqResetOk = (sp.bitmap === bmp0 && sp._lastFrame[2] === 60 && sp._lastFrame[3] === 40 && sp._bitmaps === null);

        // P1-3: Game_Screen.showPicture DText fast path checks realTime, dPictureFileName, _spinDuration
        __showPictureBaseCalls = 0;
        $gameScreen.dTextValue = 'HP 10\n'; $gameScreen.dTextOriginal = 'HP \\V[1]\n';
        $gameScreen.dUsingVariables = [1]; $gameScreen.dTextRealTime = false; $gameScreen.dTextSize = 24;
        $gameScreen.showPicture(10, '', 0, 10, 20, 100, 100, 255, 0);
        var c1 = __showPictureBaseCalls; // 1
        // Toggle REAL_TIME ON with same rendered text -> MUST NOT skip!
        $gameScreen.dTextValue = 'HP 10\n'; $gameScreen.dTextOriginal = 'HP \\V[1]\n';
        $gameScreen.dUsingVariables = [1]; $gameScreen.dTextRealTime = true; $gameScreen.dTextSize = 24;
        $gameScreen.showPicture(10, '', 0, 10, 20, 100, 100, 255, 0);
        var realTimeUpdated = (__showPictureBaseCalls === c1 + 1 && $gameScreen.picture(10).dTextInfo.realTime === true);
        // Exact same REAL_TIME DText -> fast-path reuse!
        $gameScreen.dTextValue = 'HP 10\n'; $gameScreen.dTextOriginal = 'HP \\V[1]\n';
        $gameScreen.dUsingVariables = [1]; $gameScreen.dTextRealTime = true; $gameScreen.dTextSize = 24;
        $gameScreen.showPicture(10, '', 0, 10, 20, 100, 100, 255, 0);
        var exactReuseOk = (__showPictureBaseCalls === c1 + 1);
        // Active _spinDuration > 0 -> MUST NOT skip!
        $gameScreen.picture(10)._spinDuration = 12;
        $gameScreen.dTextValue = 'HP 10\n'; $gameScreen.dTextOriginal = 'HP \\V[1]\n';
        $gameScreen.dUsingVariables = [1]; $gameScreen.dTextRealTime = true; $gameScreen.dTextSize = 24;
        $gameScreen.showPicture(10, '', 0, 10, 20, 100, 100, 255, 0);
        var spinGuardOk = (__showPictureBaseCalls === c1 + 2 && $gameScreen.picture(10)._spinDuration === 0);
        // Active dPictureFileName != null -> MUST NOT skip!
        $gameScreen.dPictureFileName = 'dynamic_file';
        $gameScreen.dTextValue = 'HP 10\n'; $gameScreen.dTextOriginal = 'HP \\V[1]\n';
        $gameScreen.dUsingVariables = [1]; $gameScreen.dTextRealTime = true; $gameScreen.dTextSize = 24;
        $gameScreen.showPicture(10, '', 0, 10, 20, 100, 100, 255, 0);
        var dFileGuardOk = (__showPictureBaseCalls === c1 + 3 && $gameScreen.picture(10)._name === 'dynamic_file');

        // P1-4: WebAudio.prototype.fadeOut(0) calls stop() and fires stop listeners cleanly
        var wa = new WebAudio('audio/me/Test.ogg');
        var stopFired = 0;
        wa.addStopListener(function() { stopFired++; });
        wa.play(false, 0);
        var wasPlaying = wa.isPlaying();
        wa.fadeOut(0);
        var fadeZeroOk = (wasPlaying && !wa.isPlaying() && stopFired === 1);

        // P1-5: D_TEXT_SETTING REAL_TIME / WINDOW strict 'ON' only (reject 'TRUE'); recursive \V[n] falls back!
        var giDt = new Game_Interpreter(0);
        giDt.pluginCommand('D_TEXT_SETTING', ['REAL_TIME', 'TRUE']);
        var rtRejectTrue = ($gameScreen.dTextRealTime === false);
        giDt.pluginCommand('D_TEXT_SETTING', ['REAL_TIME', 'ON']);
        var rtAcceptOn = ($gameScreen.dTextRealTime === true);
        giDt.pluginCommand('D_TEXT_SETTING', ['WINDOW', 'TRUE']);
        var winRejectTrue = ($gameScreen.dWindowFrame === false);
        giDt.pluginCommand('D_TEXT_SETTING', ['WINDOW', 'ON']);
        var winAcceptOn = ($gameScreen.dWindowFrame === true);
        __dtextPluginCmdCalls = 0;
        $gameVariables.setValue(50, '\\V[51]');
        giDt.pluginCommand('D_TEXT', ['Score:\\V[50]', '24']);
        var recVarFallbackOk = (__dtextPluginCmdCalls === 1);

        // P2-1: Lazy Window._refreshAllParts eagerly calls _roundWhUp()
        var w = new Window();
        w._refreshAllParts();
        var p21WinOk = (w._width === 11 && w._height === 21);

        // P2-3: SpriteWeatherEX Snow 1 disables fuseWt when Math.abs($gameScreen._shake) > 1e-4
        var swx = new SpriteWeatherEX(0);
        $gameScreen._shake = 0;
        Graphics.frameCount = 50;
        swx.update();
        var snowNoShakeFuse = (swx._winterSkipChildTransformFrame === 50);
        $gameScreen._shake = 6;
        Graphics.frameCount = 51;
        swx.update();
        var snowShakeBypass = (swx._winterSkipChildTransformFrame !== 51);
        $gameScreen._shake = 0;

        // P2-7: _winterAutorunList & _winterTermsPatched are non-enumerable
        DataManager.onLoad($dataSystem);
        $gameMap.setupAutorunCommonEvent();
        var nonEnumOk = ($dataSystem._winterTermsPatched === true &&
                         Object.keys($dataSystem).indexOf('_winterTermsPatched') === -1 &&
                         Array.isArray($dataCommonEvents._winterAutorunList) &&
                         Object.keys($dataCommonEvents).indexOf('_winterAutorunList') === -1);

        return [
          croppedOk, staticResetOk, seqResetOk,
          realTimeUpdated, exactReuseOk, spinGuardOk, dFileGuardOk,
          fadeZeroOk,
          rtRejectTrue, rtAcceptOn, winRejectTrue, winAcceptOn, recVarFallbackOk,
          p21WinOk, snowNoShakeFuse, snowShakeBypass, nonEnumOk
        ].map(function(x){ return x ? '1' : '0'; }).join('');
      })()
    )JS", out, err), err);
    TEST_CHECK_MSG(out == "11111111111111111", "Non-interpreter #186 P1/P2 checks failed: " + out);

    TEST_CHECK_MSG(bridge.js_error_count() == 0u, bridge.last_error());
    bridge.shutdown();
    std::printf("[TEST] MV Parity Audit (#185/#186) ALL P0/P1/P2 unit regressions OK\n");
}

void test_universal_pcc_hitpoint_and_manual_cum_unit() {
    TempDir tmp;
    write_bytes(tmp.path / "data" / "System.json",
                R"({"hasEncryptedImages":false,"hasEncryptedAudio":false,"encryptionKey":""})");
    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK_MSG(vfs.mount(tmp.path.string(), err), err);

    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        globalThis.$gameSwitches = { _data: [] };
        globalThis.$gameVariables = { _data: [] };
        globalThis.$gameScreen = { _brightness: 255, _pictureCidArray: [], _pictureDidArray: [] };
        globalThis.$gameMap = {
          _mapId: 10,
          _events: [null],
          _interpreter: { _eventId: 0, _list: null, _childInterpreter: null },
          isEventRunning: function() { return false; },
          isAnyEventStarting: function() { return false; }
        };
        globalThis.$gameMessage = { _texts: [], _choices: [], _numInputVariableId: 0, _itemChoiceVariableId: 0, _permissionClose: true };
        globalThis.$gamePlayer = { _transferring: false };
        globalThis.$dataMap = { width: 20, height: 15 };

        globalThis.__makePic = function(id, x, y, w, h, drawFn) {
          var cv = document.createElement('canvas');
          cv.width = w;
          cv.height = h;
          var c2d = cv.getContext('2d');
          drawFn(c2d);
          return {
            _pictureId: id, visible: true, opacity: 255, worldAlpha: 1.0,
            _bitmap: { _url: 'img/pictures/syn_' + id + '.png', width: w, height: h },
            texture: {
              frame: { x: 0, y: 0, width: w, height: h },
              baseTexture: { source: cv }
            },
            worldTransform: { a: 1, b: 0, c: 0, d: 1, tx: x, ty: y },
            anchor: { x: 0, y: 0 },
            isBitmapReady: function() { return true; }
          };
        };

        globalThis.__alphaOf = function(pic, rx, ry) {
          var px = Math.floor(rx - pic.worldTransform.tx);
          var py = Math.floor(ry - pic.worldTransform.ty);
          return __winter.canvasGetAlphaPixel(pic.texture.baseTexture.source._surf, px, py);
        };

        // 1. Hollow center (like Pic #70 Time_Morning) + solid center control (#71)
        var p70 = __makePic(70, 580, 350, 169, 46, function(ctx) {
          ctx.fillStyle = '#ffffff';
          ctx.fillRect(0, 1, 169, 18);   // top chevrons (y=1..18)
          ctx.fillRect(0, 28, 169, 18);  // bottom plate (y=28..45); gap y=19..27 covers center y=24!
        });
        var p71 = __makePic(71, 20, 20, 60, 40, function(ctx) {
          ctx.fillStyle = '#00ff00';
          ctx.fillRect(0, 0, 60, 40);
        });

        // 2. Higher-z clickable occlusion: #21 covers #20's center, leaving 20px rim on #20
        var p20 = __makePic(20, 100, 100, 120, 120, function(ctx) {
          ctx.fillStyle = '#ff0000';
          ctx.fillRect(0, 0, 120, 120);
        });
        var p21 = __makePic(21, 120, 120, 80, 80, function(ctx) {
          ctx.fillStyle = '#0000ff';
          ctx.fillRect(0, 0, 80, 80);
        });

        // 3. Narrow 4px exposed rim (all 9x9 interior grid points occluded -> forces 32x32 non_empty_bounds scan!)
        var p22 = __makePic(22, 300, 100, 100, 100, function(ctx) {
          ctx.fillStyle = '#ffff00';
          ctx.fillRect(0, 0, 100, 100);
        });
        var p23 = __makePic(23, 304, 104, 92, 92, function(ctx) {
          ctx.fillStyle = '#ff00ff';
          ctx.fillRect(0, 0, 92, 92);
        });

        // 4. 100% occluded fallback (#24 fully covered by higher-z #25 -> falls back gracefully to opaque pixel on #24)
        var p24 = __makePic(24, 500, 100, 40, 40, function(ctx) {
          ctx.fillStyle = '#00ffff';
          ctx.fillRect(0, 0, 40, 40);
        });
        var p25 = __makePic(25, 490, 90, 60, 60, function(ctx) {
          ctx.fillStyle = '#888888';
          ctx.fillRect(0, 0, 60, 60);
        });

        // 5. Edge-clamped narrow targets:
        //    #40 at x=744..745 (raw center 744.5 rounds to 745 -> out of [0..744]!)
        //    #41 at x=-30..+10 (left-clamped)
        //    #42 at y=399..400 (raw center 399.5 rounds to 400 -> out of [0..399]!)
        var p40 = __makePic(40, 744, 100, 40, 40, function(ctx) {
          ctx.fillStyle = '#ffffff';
          ctx.fillRect(0, 0, 40, 40);
        });
        var p41 = __makePic(41, -30, 150, 40, 40, function(ctx) {
          ctx.fillStyle = '#ffffff';
          ctx.fillRect(0, 0, 40, 40);
        });
        var p42 = __makePic(42, 200, 399, 40, 40, function(ctx) {
          ctx.fillStyle = '#ffffff';
          ctx.fillRect(0, 0, 40, 40);
        });

        $gameScreen._pictureCidArray[70] = [0, 220];
        $gameScreen._pictureCidArray[71] = [0, 220];
        $gameScreen._pictureCidArray[20] = [0, 9];
        $gameScreen._pictureCidArray[21] = [0, 9];
        $gameScreen._pictureCidArray[22] = [0, 9];
        $gameScreen._pictureCidArray[23] = [0, 9];
        $gameScreen._pictureCidArray[24] = [0, 9];
        $gameScreen._pictureCidArray[25] = [0, 9];
        $gameScreen._pictureCidArray[40] = [0, 9];
        $gameScreen._pictureCidArray[41] = [0, 9];
        $gameScreen._pictureCidArray[42] = [0, 9];

        globalThis.__synPics = { p70:p70, p71:p71, p20:p20, p21:p21, p22:p22, p23:p23, p24:p24, p25:p25, p40:p40, p41:p41, p42:p42 };
        globalThis.SceneManager = {
          _scene: {
            constructor: { name: 'Scene_Map' },
            _fadeDuration: 0,
            _windowLayer: { children: [] },
            _spriteset: {
              _pictureContainer: {
                children: [p70, p71, p20, p21, p22, p23, p24, p25, p40, p41, p42]
              }
            }
          },
          _nextScene: null
        };
      })();
    )JS", "<syn_pcc_setup>", err), err);

    MvUiInputState ui{};
    bridge.query_ui_input_state(ui);

    auto find_t = [&](int id) -> const MvInteractiveTarget* {
        for (const auto& t : ui.targets) {
            if (t.id == id) return &t;
        }
        return nullptr;
    };
    auto check_alpha = [&](const char* pic_key, float hx, float hy) -> int {
        const int rx = static_cast<int>(std::floor(hx + 0.5f));
        const int ry = static_cast<int>(std::floor(hy + 0.5f));
        std::string a;
        TEST_CHECK_MSG(bridge.eval_to_string(
            std::string("String(__alphaOf(__synPics.") + pic_key + ", " +
                std::to_string(rx) + ", " + std::to_string(ry) + "))",
            a, err), err);
        return std::atoi(a.c_str());
    };

    // (a) Transparent-center #70 vs solid-center #71
    {
        const auto* t70 = find_t(70);
        const auto* t71 = find_t(71);
        TEST_CHECK(t70 != nullptr && t71 != nullptr);
        TEST_CHECK_MSG(t70->has_custom_click, "Hollow #70 must set has_custom_click == true");
        TEST_CHECK_MSG(!t71->has_custom_click, "Solid unoccluded #71 must take fast path (has_custom_click == false)");
        TEST_CHECK_MSG(std::fabs(t70->rect.x - 580.0f) < 1e-3f && std::fabs(t70->rect.w - 165.0f) < 1e-3f,
                       "Hollow #70 rect must stay visually untouched");
        TEST_CHECK_MSG(check_alpha("p70", t70->hit_x(), t70->hit_y()) > 0,
                       "Hollow #70 hit point must be opaque");
    }

    // (b) Higher-z clickable occlusion avoidance (#20 occluded by #21)
    {
        const auto* t20 = find_t(20);
        const auto* t21 = find_t(21);
        TEST_CHECK(t20 != nullptr && t21 != nullptr);
        TEST_CHECK_MSG(!t21->has_custom_click, "Topmost unoccluded #21 keeps geometric center");
        TEST_CHECK_MSG(t20->has_custom_click, "Occluded #20 must compute custom unoccluded hit point");
        TEST_CHECK_MSG(check_alpha("p20", t20->hit_x(), t20->hit_y()) > 0,
                       "#20 hit point must be opaque on #20");
        TEST_CHECK_MSG(check_alpha("p21", t20->hit_x(), t20->hit_y()) == 0,
                       "#20 hit point must avoid higher-z occluder #21");
    }

    // (c) Narrow 4px exposed rim (#22 occluded by #23 across all 9x9 interior samples -> 32x32 fallback!)
    {
        const auto* t22 = find_t(22);
        TEST_CHECK(t22 != nullptr && t22->has_custom_click);
        TEST_CHECK_MSG(check_alpha("p22", t22->hit_x(), t22->hit_y()) > 0,
                       "Narrow-rim #22 hit point must be opaque on #22");
        TEST_CHECK_MSG(check_alpha("p23", t22->hit_x(), t22->hit_y()) == 0,
                       "Narrow-rim #22 hit point must find exposed rim outside #23 via 32x32 fallback");
    }

    // (d) 100% occluded #24 gracefully falls back to an opaque pixel on #24
    {
        const auto* t24 = find_t(24);
        TEST_CHECK(t24 != nullptr && t24->has_custom_click);
        TEST_CHECK_MSG(check_alpha("p24", t24->hit_x(), t24->hit_y()) > 0,
                       "100% occluded #24 must still fall back to an opaque pixel on #24");
    }

    // (e) Edge-clamped targets (#40 right edge x=744..745, #41 left edge x=-30..+10, #42 bottom y=399..400)
    {
        const auto* t40 = find_t(40);
        const auto* t41 = find_t(41);
        const auto* t42 = find_t(42);
        TEST_CHECK(t40 != nullptr && t41 != nullptr && t42 != nullptr);
        const int rx40 = static_cast<int>(std::floor(t40->hit_x() + 0.5f));
        const int ry40 = static_cast<int>(std::floor(t40->hit_y() + 0.5f));
        TEST_CHECK_MSG(t40->has_custom_click && rx40 == 744 && ry40 >= 100 && ry40 <= 139,
                       "Right-edge clamped #40 must clamp rounded hit_x inside [0, 744]");
        TEST_CHECK_MSG(check_alpha("p40", t40->hit_x(), t40->hit_y()) > 0,
                       "Right-edge clamped #40 hit point must be opaque");

        const int rx41 = static_cast<int>(std::floor(t41->hit_x() + 0.5f));
        const int ry41 = static_cast<int>(std::floor(t41->hit_y() + 0.5f));
        TEST_CHECK_MSG(rx41 >= 0 && rx41 <= 9 && ry41 >= 150 && ry41 <= 189,
                       "Left-edge clamped #41 must round inside visible [0..9]");
        TEST_CHECK_MSG(check_alpha("p41", t41->hit_x(), t41->hit_y()) > 0,
                       "Left-edge clamped #41 hit point must be opaque");

        const int rx42 = static_cast<int>(std::floor(t42->hit_x() + 0.5f));
        const int ry42 = static_cast<int>(std::floor(t42->hit_y() + 0.5f));
        TEST_CHECK_MSG(t42->has_custom_click && ry42 == 399 && rx42 >= 200 && rx42 <= 239,
                       "Bottom-edge clamped #42 must clamp rounded hit_y inside [0, 399]");
        TEST_CHECK_MSG(check_alpha("p42", t42->hit_x(), t42->hit_y()) > 0,
                       "Bottom-edge clamped #42 hit point must be opaque");
    }

    // (f) 3P H-scene: non-active heroine #32 behind higher-z active protagonist #34 avoids #34!
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        var p31 = __makePic(31, 40, 100, 100, 100, function(ctx) {
          ctx.fillStyle = '#ff0000'; ctx.fillRect(0, 0, 100, 100);
        });
        var p32 = __makePic(32, 200, 100, 120, 120, function(ctx) {
          ctx.fillStyle = '#00ff00'; ctx.fillRect(0, 0, 120, 120);
        });
        var p34 = __makePic(34, 220, 120, 80, 80, function(ctx) {
          ctx.fillStyle = '#0000ff'; ctx.fillRect(0, 0, 80, 80);
        });
        $gameScreen._pictureCidArray = [];
        $gameScreen._pictureCidArray[31] = [0, 163];
        $gameScreen._pictureCidArray[32] = [0, 163];
        $gameScreen._pictureCidArray[34] = [0, 163];
        SceneManager._scene._spriteset._pictureContainer.children = [p31, p32, p34];
        __synPics.p31 = p31; __synPics.p32 = p32; __synPics.p34 = p34;
        $gameMap._mapId = 10;
        $gameSwitches._data[41] = true;
        $gameSwitches._data[78] = false;
        $gameVariables._data[262] = 1;
        $gameVariables._data[263] = 2;
        $gameVariables._data[281] = 1; // active couple is #31 + #34; #32 is non-active!
      })();
    )JS", "<syn_3p_occlusion>", err), err);
    bridge.query_ui_input_state(ui);
    {
        TEST_CHECK(ui.gameplay_mode == MvGameplayMode::HSceneGauge && ui.active_couple_target_id == 31);
        const auto* t32 = find_t(32);
        TEST_CHECK_MSG(t32 != nullptr && t32->has_custom_click,
                       "Non-active 3P heroine #32 occluded by #34 must pick unoccluded opaque hit point");
        TEST_CHECK_MSG(check_alpha("p32", t32->hit_x(), t32->hit_y()) > 0 &&
                           check_alpha("p34", t32->hit_x(), t32->hit_y()) == 0,
                       "Non-active 3P heroine #32 hit point must land on #32 outside #34");
    }

    // (g) Read-only `can_manual_cum` matrix across CE 120, Map026 (Sw[355] vs pre-cum),
    //     Sw[25] skill-follow, Sw[60], Sw[115], and non-map scenes.
    {
        auto reset_cum_switches = [&](int map_id, bool ce120_base) {
            TEST_CHECK_MSG(bridge.eval_code(
                "$gameMap._mapId = " + std::to_string(map_id) + ";"
                "$gameSwitches._data = [];"
                "SceneManager._scene.constructor.name = 'Scene_Map';" +
                    std::string(ce120_base
                                    ? "$gameSwitches._data[1]=true;$gameSwitches._data[41]=true;$gameSwitches._data[356]=true;"
                                    : ""),
                "<cum_reset>", err), err);
        };

        // CE 120 baseline on Map010 -> true
        reset_cum_switches(10, true);
        bridge.query_ui_input_state(ui);
        TEST_CHECK_MSG(ui.can_manual_cum, "CE 120 baseline (Sw[1,41,356]=ON, all blockers OFF) must set can_manual_cum == true");

        // Missing each required CE 120 switch -> false
        for (int req_sw : {1, 41, 356}) {
            reset_cum_switches(10, true);
            TEST_CHECK_MSG(bridge.eval_code(
                "$gameSwitches._data[" + std::to_string(req_sw) + "] = false;", "<cum_req>", err), err);
            bridge.query_ui_input_state(ui);
            TEST_CHECK_MSG(!ui.can_manual_cum,
                           "Missing required CE 120 switch " + std::to_string(req_sw) + " must clear can_manual_cum");
        }

        // Every CE 120 blocker switch (including Sw[25] skill-follow, Sw[60], Sw[115]) -> false
        for (int blk_sw : {240, 78, 1635, 6, 255, 60, 42, 39, 25, 115}) {
            reset_cum_switches(10, true);
            TEST_CHECK_MSG(bridge.eval_code(
                "$gameSwitches._data[" + std::to_string(blk_sw) + "] = true;", "<cum_blk>", err), err);
            bridge.query_ui_input_state(ui);
            TEST_CHECK_MSG(!ui.can_manual_cum,
                           "CE 120 blocker Sw[" + std::to_string(blk_sw) + "] must clear can_manual_cum");
        }

        // Map026 EV038: pre-cum (Sw[355]=OFF) -> false; active cum (Sw[355]=ON) -> true
        reset_cum_switches(26, false);
        bridge.query_ui_input_state(ui);
        TEST_CHECK_MSG(!ui.can_manual_cum, "Map026 pre-cum (Sw[355]=OFF) must keep can_manual_cum == false");

        TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[355] = true;", "<cum_m26_on>", err), err);
        bridge.query_ui_input_state(ui);
        TEST_CHECK_MSG(ui.can_manual_cum, "Map026 Sw[355]=ON (blockers OFF) must set can_manual_cum == true");

        // Map026 blockers: Sw[115], Sw[78], Sw[25] -> false
        for (int m26_blk : {115, 78, 25}) {
            reset_cum_switches(26, false);
            TEST_CHECK_MSG(bridge.eval_code(
                "$gameSwitches._data[355] = true; $gameSwitches._data[" + std::to_string(m26_blk) + "] = true;",
                "<cum_m26_blk>", err), err);
            bridge.query_ui_input_state(ui);
            TEST_CHECK_MSG(!ui.can_manual_cum,
                           "Map026 blocker Sw[" + std::to_string(m26_blk) + "] must clear can_manual_cum");
        }

        // Sw[355]=ON on non-Map026 (Map010) without CE 120 switches -> false
        reset_cum_switches(10, false);
        TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[355] = true;", "<cum_m10_355>", err), err);
        bridge.query_ui_input_state(ui);
        TEST_CHECK_MSG(!ui.can_manual_cum, "Sw[355] must only enable map26_cum_ok on Map026");

        // Non-map scene -> false
        reset_cum_switches(10, true);
        TEST_CHECK_MSG(bridge.eval_code("SceneManager._scene.constructor.name = 'Scene_Menu';", "<cum_menu>", err), err);
        bridge.query_ui_input_state(ui);
        TEST_CHECK_MSG(!ui.can_manual_cum, "Non-map scene must report can_manual_cum == false");
    }

    TEST_CHECK_MSG(bridge.js_error_count() == 0u, bridge.last_error());
    bridge.shutdown();
    std::printf("[TEST] Universal PCC hitpoint + occlusion + edge-clamp + can_manual_cum unit OK\n");
}

void test_ux_flags_ambient_skill_fallback_reload_and_menko_unit() {
    std::string err;
    vfs::RpgmvVfs vfs;

    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    const char* setup_js = R"JS(
      (function() {
        globalThis.__winterPluginsLoaded = true;
        globalThis.Utils = {};
        globalThis.SceneManager = {};
        globalThis.Graphics = {
          width: 745, height: 400, _width: 745, _height: 400,
          boxWidth: 745, boxHeight: 400, frameCount: 1
        };
        globalThis.Input = { clear: function() {} };
        globalThis.TouchInput = { clear: function() {} };
        globalThis.AudioManager = {};
        globalThis.WebAudio = function() {};
        globalThis.Decrypter = {};
        globalThis.Bitmap = function() {};
        globalThis.Sprite = function() {};
        globalThis.WindowLayer = function() {};
        WindowLayer.prototype.initialize = function() {};
        globalThis.Game_Interpreter = function() {};
        globalThis.Game_Interpreter.prototype.pluginCommand = function() {};

        globalThis.Game_Message = function() { this.clear(); };
        Game_Message.prototype.clear = function() {
          this._texts = [];
          this._choices = [];
          this._numInputVariableId = 0;
          this._itemChoiceVariableId = 0;
          this._permissionClose = true;
          this._canMovePlayer = false;
          this._lastText = false;
          this._finishDisp = false;
          this._terminate = false;
        };
        Game_Message.prototype.clearText = function() {
          this._lastText = false;
          this._texts = [];
        };
        Game_Message.prototype.add = function(text) { this._texts.push(text); };
        Game_Message.prototype.hasText = function() { return this._texts.length > 0; };
        Game_Message.prototype.isChoice = function() { return this._choices.length > 0; };
        Game_Message.prototype.isNumberInput = function() { return this._numInputVariableId > 0; };
        Game_Message.prototype.isItemChoice = function() { return this._itemChoiceVariableId > 0; };
        Game_Message.prototype.isBusyBase = function() {
          return this.hasText() || this.isChoice() || this.isNumberInput() || this.isItemChoice();
        };
        Game_Message.prototype.canClose = function() { return this._permissionClose; };
        Game_Message.prototype.permitClose = function() { this._permissionClose = true; };
        Game_Message.prototype.prohibitClose = function() { this._permissionClose = false; };
        Game_Message.prototype.lastText = function() { this._lastText = true; };
        Game_Message.prototype.setFinishDisp = function() { this._finishDisp = true; };
        Game_Message.prototype.setTerminate = function() { this._terminate = true; };
        Game_Message.prototype.windowMessageEx = function() { return this._window_MessageEx; };
        Game_Message.prototype.terminate = function() {
          if (!this.isBusyBase()) return;
          this.permitClose();
          this.lastText();
          this.setFinishDisp();
          this.setTerminate();
          var message = this.windowMessageEx();
          if (message) {
            message.terminateMessage();
          }
        };

        globalThis.Game_MessageEx = function() {
          this._data = [new Game_Message(), new Game_Message(), new Game_Message()];
        };
        Game_MessageEx.prototype.window = function(id) { return this._data[id]; };

        globalThis.Window_Message = function(gm) {
          this._gameMessage = gm;
          this.visible = true;
          this._openness = 0;
          this._opening = false;
          this._closing = false;
          Object.defineProperty(this, 'openness', {
            get: function() { return this._openness; },
            set: function(v) { this._openness = Math.max(0, Math.min(255, v)); },
            configurable: true
          });
        };
        Window_Message.prototype.startMessage = function() {
          this._openness = 255;
          this._opening = false;
          this._closing = false;
        };
        Window_Message.prototype.close = function() {
          this._closing = true;
          this._opening = false;
        };
        Window_Message.prototype.terminateMessage = function() {
          this._gameMessage.lastText();
          if (this._gameMessage.canClose()) {
            this.close();
            this._gameMessage.clear();
          }
        };
        Window_Message.prototype.update = function() {
          if (this._closing) {
            this._openness = Math.max(0, this._openness - 32);
            if (this._openness <= 0) this._closing = false;
          }
        };

        globalThis.Window_MessageEx = function(id, gm) {
          Window_Message.call(this, gm);
          this._windowId = id;
        };
        Window_MessageEx.prototype = Object.create(Window_Message.prototype);
        Window_MessageEx.prototype.constructor = Window_MessageEx;
        Window_MessageEx.prototype.startMessage = function() {
          this._openness = 255;
          this._opening = false;
          this._closing = false;
        };
      })();
    )JS";
    TEST_CHECK_MSG(bridge.eval_code(setup_js, "<ux_flags_proto_setup>", err), err);
    TEST_CHECK_MSG(bridge.install_mv_post_hooks(err), err);

    const char* world_js = R"JS(
      (function() {
        var sw = new Array(2000).fill(false);
        var va = new Array(2000).fill(0);
        globalThis.$gameSwitches = { _data: sw, value: function(id) { return !!sw[id]; } };
        globalThis.$gameVariables = { _data: va, value: function(id) { return va[id] || 0; } };
        globalThis.$gameParty = { _items: {} };
        globalThis.$gameSystem = { _visibleMapHpGauges: new Array(20).fill(false) };
        globalThis.$dataMap = { events: [] };
        globalThis.$gamePlayer = { _transferring: false };

        globalThis.$gameMessageEx = new Game_MessageEx();
        globalThis.$gameMessage = $gameMessageEx.window(0);
        var gm1 = $gameMessageEx.window(1);
        var gm2 = $gameMessageEx.window(2);
        var win0 = new Window_Message($gameMessage);
        var win1 = new Window_MessageEx(1, gm1);
        var win2 = new Window_MessageEx(2, gm2);
        $gameMessage._window_MessageEx = win0;
        gm1._window_MessageEx = win1;
        gm2._window_MessageEx = win2;

        globalThis.__gm1 = gm1;
        globalThis.__gm2 = gm2;
        globalThis.__win1 = win1;
        globalThis.__win2 = win2;

        globalThis.$gameScreen = {
          _brightness: 255,
          _pictures: [],
          _pictureCidArray: [],
          _pictureDidArray: [],
          realPictureId: function(id) { return id; }
        };

        globalThis.__ce120 = { _commonEventId: 120, _interpreter: { _list: null } };
        globalThis.__mapRunning = false;
        globalThis.$gameMap = {
          _mapId: 10,
          _events: [],
          _commonEvents: [
            { _commonEventId: 1, _interpreter: { _list: null } },
            { _commonEventId: 118, _interpreter: { _list: null } },
            globalThis.__ce120
          ],
          _interpreter: { _list: null },
          isEventRunning: function() { return !!globalThis.__mapRunning; },
          isAnyEventStarting: function() { return false; }
        };

        globalThis.__selWin = {
          visible: false, openness: 0, active: false,
          maxItems: function() { return 2; }
        };
        globalThis.__pcont = { children: [] };
        globalThis.SceneManager = {
          _nextScene: null,
          _scene: {
            constructor: { name: 'Scene_Map' },
            _fadeDuration: 0,
            _messageWindow: win0,
            _messageExWindows: [win0, win1, win2],
            _windowLayer: { children: [globalThis.__selWin] },
            _spriteset: { _pictureContainer: globalThis.__pcont }
          }
        };
      })();
    )JS";
    TEST_CHECK_MSG(bridge.eval_code(world_js, "<ux_flags_world_setup>", err), err);

    MvUiInputState ui{};
    std::string out;

    // ------------------------------------------------------------------------
    // 1. Ambient EMW without \^ + Game_Message.terminate() 7-frame close animation
    // ------------------------------------------------------------------------
    // (1a) EMW prohibitClose bubble WITHOUT \^ stamps _winterAmbientBubble on Window_MessageEx
    //      (zero custom properties on Game_Message) and keeps has_blocking_message_window == false.
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " __mapRunning = false;"
        " __gm1.clear(); __gm1.prohibitClose(); __gm1.add('Ambient hint without auto-close');"
        " __win1.startMessage();"
        " var noPollute = !('_winterAmbientBubble' in __gm1) && !('_winterHasAutoClose' in __gm1);"
        " return (__win1._winterAmbientBubble === true && noPollute) ? '1' : '0';"
        "})()", out, err), err);
    TEST_CHECK_MSG(out == "1", "EMW prohibitClose without \\^ must stamp win._winterAmbientBubble without polluting Game_Message");
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.has_blocking_message_window && !ui.is_message_busy,
                   "Ambient EMW without \\^ must NOT set has_blocking_message_window or is_message_busy");

    // (1b) Even if opened while mapRunning==true (so _winterAmbientBubble starts false),
    //      calling gm.terminate() while _permissionClose===false stamps win._winterAmbientBubble=true
    //      and keeps has_blocking_message_window == false throughout all 7 close-animation frames!
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " __mapRunning = true;"
        " __gm1.clear(); __gm1.prohibitClose(); __gm1.add('Event-opened EMW hint');"
        " __win1.startMessage();"
        " var wasFalseDuringEv = (__win1._winterAmbientBubble === false);"
        " __mapRunning = false;"
        " __gm1.terminate();"
        " return (wasFalseDuringEv && __gm1._permissionClose === true && __win1._winterAmbientBubble === true && __win1._closing) ? '1' : '0';"
        "})()", out, err), err);
    TEST_CHECK_MSG(out == "1", "Game_Message.terminate() on prohibitClose bubble must stamp win._winterAmbientBubble before permitClose");

    // Step through all 7 open closing frames (255 -> 223 -> 191 -> 159 -> 127 -> 95 -> 63 -> 31)
    for (int f = 0; f < 7; ++f) {
        bridge.query_ui_input_state(ui);
        TEST_CHECK_MSG(!ui.has_blocking_message_window && !ui.is_message_busy,
                       "Closing ambient EMW frame " + std::to_string(f) +
                           " must NOT spike has_blocking_message_window");
        TEST_CHECK_MSG(bridge.eval_code("__win1.update();", "<emw_close_step>", err), err);
    }
    // Check last non-zero frame (openness == 31), then final update hits openness == 0 and clears flag
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.has_blocking_message_window,
                   "Final open frame (openness=31) of ambient EMW close must stay non-blocking");
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){ __win1.update(); return (__win1.openness === 0 && __win1._winterAmbientBubble === false) ? '1' : '0'; })()",
        out, err), err);
    TEST_CHECK_MSG(out == "1", "Ambient EMW flag must clear cleanly once openness reaches 0");

    // (1c) Real blocking dialogue on the same window: !prohibitClose -> blocks while open AND while closing!
    TEST_CHECK_MSG(bridge.eval_to_string(
        "(function(){"
        " __mapRunning = false;"
        " __gm1.clear(); __gm1.permitClose(); __gm1.add('Real blocking dialogue');"
        " __win1.startMessage();"
        " return (__win1._winterAmbientBubble === false) ? '1' : '0';"
        "})()", out, err), err);
    TEST_CHECK_MSG(out == "1", "Real blocking dialogue must clear win._winterAmbientBubble");
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.has_blocking_message_window && ui.is_message_busy,
                   "Real blocking dialogue must set has_blocking_message_window and is_message_busy");
    TEST_CHECK_MSG(bridge.eval_code("__gm1.terminate(); __win1.update();", "<real_dlg_close>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.has_blocking_message_window,
                   "Real blocking dialogue close animation must keep has_blocking_message_window == true");
    TEST_CHECK_MSG(bridge.eval_code("while (__win1.openness > 0) __win1.update();", "<real_dlg_drain>", err), err);

    // (1d) Queuing a real blocking message mid-ambient-close immediately flips blocking true,
    //      and choices / mapRunning dialogue with prohibitClose still block reliably.
    TEST_CHECK_MSG(bridge.eval_code(
        "__gm1.clear(); __gm1.prohibitClose(); __gm1.add('ambient'); __win1.startMessage();"
        "__gm1.terminate(); __win1.update();" // openness=223, _winterAmbientBubble=true
        "__gm1.add('Newly queued real dialogue');", // _permissionClose is true now!
        "<mid_close_real_msg>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.has_blocking_message_window && ui.is_message_busy,
                   "Real closeable message queued during ambient close must immediately block");
    TEST_CHECK_MSG(bridge.eval_code("while (__win1.openness > 0) __win1.update(); __gm1.clear();", "<drain_mid>", err), err);

    // Choices even with prohibitClose must block
    TEST_CHECK_MSG(bridge.eval_code(
        "__gm2.clear(); __gm2.prohibitClose(); __gm2._choices = ['Yes', 'No']; __win2.startMessage();",
        "<choice_prohibit>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.has_blocking_message_window && ui.is_choice_queued,
                   "Choices must ALWAYS set has_blocking_message_window even with prohibitClose");
    TEST_CHECK_MSG(bridge.eval_code("__win2.openness = 0; __gm2.clear();", "<clr_choice>", err), err);

    // mapRunning normal dialogue with prohibitClose must block
    TEST_CHECK_MSG(bridge.eval_code(
        "__mapRunning = true; __gm2.clear(); __gm2.prohibitClose(); __gm2.add('Tutorial line'); __win2.startMessage();",
        "<ev_prohibit>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.has_blocking_message_window,
                   "Running event dialogue with prohibitClose must still block");
    TEST_CHECK_MSG(bridge.eval_code("__mapRunning = false; __win2.openness = 0; __gm2.clear();", "<clr_ev>", err), err);

    // ------------------------------------------------------------------------
    // 2. Skill-Slot Async Fallback Rect (-10..-14) & is_skill_tab_switching (CE0120)
    // ------------------------------------------------------------------------
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        $gameSwitches._data.fill(false);
        $gameVariables._data.fill(0);
        $gameSwitches._data[1] = true; // hub_shortcuts_active / skill_holder_active / can_switch_skill_tab
        // Slot 0 (pid 10): Var[276]=1, Var[116]=0, Sprite frame 0x0 (decoding), _pictures[10] exists
        // Slot 1 (pid 11): Var[277]=2, Var[117]=1 (locked!), _pictures[11] exists -> MUST NOT export
        // Slot 2 (pid 12): Var[278]=0 (empty), _pictures[12] null -> MUST NOT export
        // Slot 3 (pid 13): Var[279]=4, Var[119]=0, Sprite NOT in pch yet, _pictures[13] exists -> fallback!
        // Slot 4 (pid 14): Var[280]=5, Var[120]=0, Sprite decoded (32x32) + _pictures[14] -> export ONCE!
        $gameVariables._data[276] = 1; $gameVariables._data[116] = 0;
        $gameVariables._data[277] = 2; $gameVariables._data[117] = 1;
        $gameVariables._data[278] = 0; $gameVariables._data[118] = 0;
        $gameVariables._data[279] = 4; $gameVariables._data[119] = 0;
        $gameVariables._data[280] = 5; $gameVariables._data[120] = 0;

        $gameScreen._pictures = [];
        $gameScreen._pictures[10] = { _opacity: 255 };
        $gameScreen._pictures[11] = { _opacity: 255 };
        $gameScreen._pictures[13] = { _opacity: 255 };
        $gameScreen._pictures[14] = { _opacity: 255 };

        var sp10Decoding = {
          _pictureId: 10, visible: true, opacity: 255, worldAlpha: 1.0,
          _bitmap: { _url: 'img/pictures/skill_1hour.png' },
          texture: { frame: { x: 0, y: 0, width: 0, height: 0 } },
          worldTransform: { a: 1, b: 0, c: 0, d: 1, tx: 179, ty: 363 },
          anchor: { x: 0, y: 0 }
        };
        var sp14Ready = {
          _pictureId: 14, visible: true, opacity: 255, worldAlpha: 1.0,
          _bitmap: { _url: 'img/pictures/skill_ready.png' },
          texture: { frame: { x: 0, y: 0, width: 32, height: 32 } },
          worldTransform: { a: 1, b: 0, c: 0, d: 1, tx: 311, ty: 363 },
          anchor: { x: 0, y: 0 }
        };
        __pcont.children = [sp10Decoding, sp14Ready];
      })();
    )JS", "<skill_fallback_setup>", err), err);

    bridge.query_ui_input_state(ui);
    {
        int cnt10 = 0, cnt11 = 0, cnt12 = 0, cnt13 = 0, cnt14 = 0;
        rhi::RectF r10{}, r13{};
        bool ok10_flags = false, ok13_flags = false;
        for (const auto& t : ui.targets) {
            if (t.id == -10) {
                ++cnt10;
                r10 = t.rect;
                ok10_flags = t.has_click && t.has_hover && !t.has_custom_click;
            } else if (t.id == -11) {
                ++cnt11;
            } else if (t.id == -12) {
                ++cnt12;
            } else if (t.id == -13) {
                ++cnt13;
                r13 = t.rect;
                ok13_flags = t.has_click && t.has_hover && !t.has_custom_click;
            } else if (t.id == -14) {
                ++cnt14;
            }
        }
        TEST_CHECK_MSG(cnt10 == 1 && ok10_flags &&
                           std::fabs(r10.x - 179.0f) < 1e-3f && std::fabs(r10.y - 363.0f) < 1e-3f &&
                           std::fabs(r10.w - 32.0f) < 1e-3f && std::fabs(r10.h - 32.0f) < 1e-3f,
                       "Decoding skill slot 0 (-10) must emit fallback rect {179,363,32,32}");
        TEST_CHECK_MSG(cnt11 == 0, "Locked skill slot 1 (Var[117]==1) must NOT emit fallback -11");
        TEST_CHECK_MSG(cnt12 == 0, "Empty skill slot 2 (Var[278]==0) must NOT emit fallback -12");
        TEST_CHECK_MSG(cnt13 == 1 && ok13_flags &&
                           std::fabs(r13.x - 278.0f) < 1e-3f && std::fabs(r13.y - 363.0f) < 1e-3f &&
                           std::fabs(r13.w - 32.0f) < 1e-3f && std::fabs(r13.h - 32.0f) < 1e-3f,
                       "Async skill slot 3 (-13) must emit fallback rect {278,363,32,32}");
        TEST_CHECK_MSG(cnt14 == 1, "Already-decoded skill slot 4 (-14) must be exported exactly once");
        TEST_CHECK_MSG(!ui.is_skill_tab_switching, "Idle CE0120 (_list==null) must report is_skill_tab_switching == false");
    }

    // Erasing $gameScreen._pictures[10] or lowering opacity < 128 suppresses fallback
    TEST_CHECK_MSG(bridge.eval_code(
        "$gameScreen._pictures[10] = null; $gameScreen._pictures[13]._opacity = 64;",
        "<skill_fallback_erased>", err), err);
    bridge.query_ui_input_state(ui);
    for (const auto& t : ui.targets) {
        TEST_CHECK_MSG(t.id != -10 && t.id != -13,
                       "Erased or low-opacity _pictures[10/13] must NOT emit skill slot fallback");
    }

    // CE0120 parallel interpreter running -> is_skill_tab_switching == true (and false when blocked)
    TEST_CHECK_MSG(bridge.eval_code("__ce120._interpreter._list = [{ code: 117, parameters: [119] }];", "<ce120_run>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_skill_tab_switching, "Running CE0120 parallel interpreter must set is_skill_tab_switching == true");

    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[240] = true;", "<ce120_sw240>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_skill_tab_switching, "Sw[240]=ON blocker must keep is_skill_tab_switching == false");

    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[240] = false; $gameSwitches._data[115] = true;", "<ce120_sw115>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_skill_tab_switching, "Sw[115]=ON manual-cum frame must keep is_skill_tab_switching == false");

    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[115] = false; __ce120._interpreter._list = null;", "<ce120_idle>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_skill_tab_switching, "Finished CE0120 (_list==null) must clear is_skill_tab_switching");

    // ------------------------------------------------------------------------
    // 3. is_hub_transient_reload matrix (Sw[74] room walk + RightPanelPage2 close)
    // ------------------------------------------------------------------------
    auto reset_reload_base = [&]() {
        TEST_CHECK_MSG(bridge.eval_code(
            "$gameMap._mapId = 10;"
            "SceneManager._scene.constructor.name = 'Scene_Map';"
            "SceneManager._scene._fadeDuration = 0;"
            "$gameScreen._brightness = 255;"
            "$gameSwitches._data.fill(false);"
            "$gameSwitches._data[1] = true;"
            "$gameSwitches._data[7] = true;"
            "__mapRunning = false;"
            "__win1.openness = 0; __gm1.clear();"
            "__win2.openness = 0; __gm2.clear();"
            "__selWin.visible = false; __selWin.openness = 0; __selWin.active = false;",
            "<reload_base>", err), err);
    };

    // (3a) RightPanelPage2 close 5f wait: !is_event_running && !Sw[3] -> true
    reset_reload_base();
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_hub_transient_reload,
                   "Map010 Sw[1]+Sw[7] with !ev && !Sw[3] (RightPanelPage2 close wait) must set is_hub_transient_reload");

    // (3b) Sw[3]=ON without Sw[74] -> false; ev running without Sw[74] -> false
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[3] = true;", "<reload_sw3>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Sw[3]=ON without Sw[74] must clear is_hub_transient_reload");

    reset_reload_base();
    TEST_CHECK_MSG(bridge.eval_code("__mapRunning = true;", "<reload_ev>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Running event without Sw[74] must clear is_hub_transient_reload");

    // (3c) Sw[74]=ON room walk (even while ev running!) -> true
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[74] = true;", "<reload_sw74>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.is_hub_transient_reload, "Map010 Sw[74]=ON room walk must set is_hub_transient_reload even while event runs");

    // (3d) Disqualifiers: map_id!=10, Sw[1]=OFF, Sw[7]=OFF, message busy, blocking window, fade, choice, non-map
    reset_reload_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[74] = true; $gameMap._mapId = 26;", "<reload_m26>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Non-Map010 must clear is_hub_transient_reload");

    reset_reload_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[74] = true; $gameSwitches._data[1] = false;", "<reload_nosw1>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Sw[1]=OFF must clear is_hub_transient_reload");

    reset_reload_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[74] = true; $gameSwitches._data[7] = false;", "<reload_nosw7>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Sw[7]=OFF must clear is_hub_transient_reload");

    reset_reload_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[74] = true; __gm1.add('blocking'); __win1.startMessage();", "<reload_msg>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Blocking message must clear is_hub_transient_reload");

    reset_reload_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[74] = true; $gameScreen._brightness = 180;", "<reload_bright>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Screen brightness < 245 (fading) must clear is_hub_transient_reload");

    reset_reload_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[74] = true; SceneManager._scene._fadeDuration = 4;", "<reload_fadedur>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Scene _fadeDuration > 0 must clear is_hub_transient_reload");

    reset_reload_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[74] = true; __selWin.visible = true; __selWin.openness = 255; __selWin.active = true;", "<reload_choice>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Active choice/selectable window must clear is_hub_transient_reload");

    reset_reload_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[74] = true; SceneManager._scene.constructor.name = 'Scene_Menu';", "<reload_menu>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.is_hub_transient_reload, "Non-Map scene must clear is_hub_transient_reload");

    // ------------------------------------------------------------------------
    // 4. can_menko_challenge full matrix (CE0647 L0-6) + has_right_click (trigger=2)
    // ------------------------------------------------------------------------
    auto reset_menko_base = [&]() {
        TEST_CHECK_MSG(bridge.eval_code(
            "$gameMap._mapId = 10;"
            "SceneManager._scene.constructor.name = 'Scene_Map';"
            "$gameSwitches._data.fill(false);"
            "$gameVariables._data.fill(0);"
            "$gameSwitches._data[1] = true;"
            "$gameSwitches._data[622] = true;"
            "$gameVariables._data[41] = 5;",
            "<menko_base>", err), err);
    };

    reset_menko_base();
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(ui.can_menko_challenge,
                   "Map010 Sw[1]+Sw[622] with all 6 CE0647 blockers clear must set can_menko_challenge == true");

    // Required guards: map_id==10, Sw[1], Sw[622]
    reset_menko_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameMap._mapId = 26;", "<menko_m26>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.can_menko_challenge, "Non-Map010 must clear can_menko_challenge");

    reset_menko_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[1] = false;", "<menko_nosw1>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.can_menko_challenge, "Sw[1]=OFF must clear can_menko_challenge");

    reset_menko_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameSwitches._data[622] = false;", "<menko_nosw622>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.can_menko_challenge, "Sw[622]=OFF must clear can_menko_challenge");

    // All 5 switch blockers from CE0647 L0-3, L6
    for (int blk : {177, 25, 39, 23, 1659}) {
        reset_menko_base();
        TEST_CHECK_MSG(bridge.eval_code(
            "$gameSwitches._data[" + std::to_string(blk) + "] = true;", "<menko_blk>", err), err);
        bridge.query_ui_input_state(ui);
        TEST_CHECK_MSG(!ui.can_menko_challenge,
                       "CE0647 blocker Sw[" + std::to_string(blk) + "] must clear can_menko_challenge");
    }

    // Var[41] == 99 blocker (CE0647 L4)
    reset_menko_base();
    TEST_CHECK_MSG(bridge.eval_code("$gameVariables._data[41] = 99;", "<menko_var41_99>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.can_menko_challenge, "Var[41]==99 must clear can_menko_challenge");

    // Non-map scene -> false
    reset_menko_base();
    TEST_CHECK_MSG(bridge.eval_code("SceneManager._scene.constructor.name = 'Scene_Menu';", "<menko_menu>", err), err);
    bridge.query_ui_input_state(ui);
    TEST_CHECK_MSG(!ui.can_menko_challenge, "Non-Map scene must clear can_menko_challenge");

    // has_right_click (PictureCallCommon trigger 2, e.g. CE0008 P_CALL_CE 21 647 2)
    reset_menko_base();
    TEST_CHECK_MSG(bridge.eval_code(R"JS(
      (function() {
        var sp20 = {
          _pictureId: 20, visible: true, opacity: 255, worldAlpha: 1.0,
          _bitmap: { _url: 'img/pictures/hero20.png' },
          texture: { frame: { x: 0, y: 0, width: 80, height: 120 } },
          worldTransform: { a: 1, b: 0, c: 0, d: 1, tx: 100, ty: 100 },
          anchor: { x: 0, y: 0 }
        };
        var sp21 = {
          _pictureId: 21, visible: true, opacity: 255, worldAlpha: 1.0,
          _bitmap: { _url: 'img/pictures/hero21.png' },
          texture: { frame: { x: 0, y: 0, width: 80, height: 120 } },
          worldTransform: { a: 1, b: 0, c: 0, d: 1, tx: 300, ty: 100 },
          anchor: { x: 0, y: 0 }
        };
        $gameScreen._pictureCidArray = [];
        $gameScreen._pictureCidArray[20] = [0, 9];
        $gameScreen._pictureCidArray[21] = [0, 9, 647];
        __pcont.children = [sp20, sp21];
      })();
    )JS", "<menko_rclick_setup>", err), err);
    bridge.query_ui_input_state(ui);
    {
        bool saw20 = false, saw21 = false;
        for (const auto& t : ui.targets) {
            if (t.id == 20) {
                saw20 = true;
                TEST_CHECK_MSG(t.has_click && !t.has_right_click,
                               "Pic #20 without trigger=2 must set has_right_click == false");
            } else if (t.id == 21) {
                saw21 = true;
                TEST_CHECK_MSG(t.has_click && t.has_right_click,
                               "Pic #21 with trigger=2 (CE0647) must set has_right_click == true");
            }
        }
        TEST_CHECK_MSG(saw20 && saw21, "Both Pic #20 and Pic #21 must be exported");
    }

    TEST_CHECK_MSG(bridge.js_error_count() == 0u, bridge.last_error());
    bridge.shutdown();
    std::printf("[TEST] UX flags (ambient EMW close + skill fallback + CE0120 + hub reload + Menko + rclick) OK\n");
}

void test_wave11_load_se_silence_and_snap_boost_unit() {
    std::string err;
    vfs::RpgmvVfs vfs;

    std::vector<std::pair<bool, char>> boost_log;
    int boost_depth = 0;

    MvBridgeConfig cfg{};
    cfg.vfs = &vfs;
    cfg.boost_scope_cb = [&](bool enabled, char reason) {
        boost_log.emplace_back(enabled, reason);
        boost_depth += enabled ? 1 : -1;
    };

    MvPixiBridge bridge;
    TEST_CHECK_MSG(bridge.init(cfg, err), err);

    const char* setup_js = R"JS(
      (function() {
        globalThis.__winterPluginsLoaded = true;
        globalThis.Utils = {};
        globalThis.Decrypter = {};
        globalThis.Sprite = function Sprite() {};
        globalThis.WindowLayer = function WindowLayer() {};
        WindowLayer.prototype.initialize = function() {};
        globalThis.Bitmap = function Bitmap(w, h) {
          this._canvas = document.createElement('canvas');
          this._canvas.width = w || 1;
          this._canvas.height = h || 1;
        };
        Bitmap.prototype._setDirty = function() {};
        globalThis.WebAudio = function WebAudio() {};
        globalThis.Graphics = { width: 64, height: 32, frameCount: 1 };
        globalThis.Scene_Battle = function Scene_Battle() {};
        globalThis.Scene_Base = function Scene_Base() {};
        globalThis.Scene_Map = function Scene_Map() {};
        globalThis.Scene_Load = function Scene_Load() {};
        Scene_Load.prototype.create = function() {};
        globalThis.Game_Message = function Game_Message() {};
        Game_Message.prototype.add = function() {};
        globalThis.Game_Interpreter = function Game_Interpreter() {};
        Game_Interpreter.prototype.clear = function() {};
        Game_Interpreter.prototype.terminate = function() {};
        Game_Interpreter.prototype.update = function() {};

        globalThis.__callOrder = [];
        globalThis.AudioManager = {
          _seStoppedCount: 0,
          stopSe: function() {
            this._seStoppedCount++;
            globalThis.__callOrder.push('stopSe');
          }
        };
        globalThis.SoundManager = {
          playLoad: function() {
            globalThis.__callOrder.push('playLoad');
          }
        };
        Scene_Load.prototype.onLoadSuccess = function() {
          SoundManager.playLoad();
        };

        globalThis.__snapThrow = false;
        globalThis.__snapRuns = 0;
        globalThis.SceneManager = {
          _scene: new PIXI.Container(),
          _nextScene: null,
          isNextScene: function(cls) { return !!(this._nextScene && this._nextScene instanceof cls); },
          snap: function() { return Bitmap.snap(this._scene); },
          snapForBackground: function() {
            globalThis.__snapRuns++;
            if (globalThis.__snapThrow) throw new Error('synthetic_snap_boom');
            this._backgroundBitmap = this.snap();
          }
        };
      })();
    )JS";
    TEST_CHECK_MSG(bridge.eval_code(setup_js, "<wave11_setup>", err), err);
    TEST_CHECK_MSG(bridge.install_mv_post_hooks(err), err);

    // 1. B11a: Scene_Load.prototype.onLoadSuccess calls AudioManager.stopSe() BEFORE SoundManager.playLoad()
    {
        std::string out;
        TEST_CHECK_MSG(bridge.eval_to_string(
            "(function(){"
            " __callOrder = [];"
            " var sl = new Scene_Load();"
            " sl.onLoadSuccess();"
            " return __callOrder.join(',') + ':' + AudioManager._seStoppedCount + ':' + (Scene_Load._winterLoadSucceeded ? '1' : '0');"
            "})()", out, err), err);
        TEST_CHECK_MSG(out == "stopSe,playLoad:1:1",
                       "B11a expected AudioManager.stopSe() before SoundManager.playLoad(), got: " + out);
    }

    // 2. B12: SceneManager.snapForBackground() 'S' boost balanced on normal, skipped, throw, and direct js_snap_stage
    {
        // (a) Normal snapForBackground (non-Scene_Map next): enters & exits 'S' boost balanced
        boost_log.clear();
        boost_depth = 0;
        TEST_CHECK_MSG(bridge.eval_code(
            "SceneManager._nextScene = null; __snapThrow = false; SceneManager.snapForBackground();",
            "<wave11_snap_ok>", err), err);
        TEST_CHECK_MSG(boost_depth == 0, "B12 normal snapForBackground leaked boost depth");
        TEST_CHECK_MSG(boost_log.size() >= 2u &&
                           boost_log.front() == std::make_pair(true, 'S') &&
                           boost_log.back() == std::make_pair(false, 'S'),
                       "B12 normal snapForBackground must bracket with 'S' boost");

        // (b) Skipped Scene_Map -> Scene_Map snapForBackground: ZERO boost calls & body skipped
        boost_log.clear();
        std::string runs_str;
        TEST_CHECK_MSG(bridge.eval_to_string(
            "(function(){"
            " var before = __snapRuns;"
            " SceneManager._nextScene = new Scene_Map();"
            " SceneManager.snapForBackground();"
            " SceneManager._nextScene = null;"
            " return String(__snapRuns - before);"
            "})()", runs_str, err), err);
        TEST_CHECK_MSG(runs_str == "0" && boost_depth == 0 && boost_log.empty(),
                       "B12 skipped Scene_Map snapForBackground must not invoke boost or body");

        // (c) Throwing snapForBackground: try/finally MUST still call boostScope(false, 'S')!
        boost_log.clear();
        std::string caught_str;
        TEST_CHECK_MSG(bridge.eval_to_string(
            "(function(){"
            " __snapThrow = true;"
            " var caught = false;"
            " try { SceneManager.snapForBackground(); } catch (e) { caught = (String(e).indexOf('synthetic_snap_boom') >= 0); }"
            " __snapThrow = false;"
            " return caught ? '1' : '0';"
            "})()", caught_str, err), err);
        TEST_CHECK_MSG(caught_str == "1" && boost_depth == 0 && boost_log.size() == 2u &&
                           boost_log[0] == std::make_pair(true, 'S') &&
                           boost_log[1] == std::make_pair(false, 'S'),
                       "B12 throwing snapForBackground leaked 'S' boost state");

        // (d) Direct js_snap_stage (W.snapStage) on both valid stage and failing (null) stage
        boost_log.clear();
        std::string snap_direct;
        TEST_CHECK_MSG(bridge.eval_to_string(
            "(function(){"
            " var c = document.createElement('canvas'); c.width = 16; c.height = 16;"
            " var ok1 = __winter.snapStage(new PIXI.Container(), c._surf, 16, 16);"
            " var ok2 = __winter.snapStage(null, c._surf, 16, 16);"
            " return (ok1 ? '1' : '0') + ':' + (ok2 ? '1' : '0');"
            "})()", snap_direct, err), err);
        TEST_CHECK_MSG(snap_direct == "1:0" && boost_depth == 0 && boost_log.size() == 4u &&
                           boost_log[0] == std::make_pair(true, 'S') &&
                           boost_log[1] == std::make_pair(false, 'S') &&
                           boost_log[2] == std::make_pair(true, 'S') &&
                           boost_log[3] == std::make_pair(false, 'S'),
                       "B12 js_snap_stage RAII guard must balance 'S' boost on both success and failure");
    }

    TEST_CHECK_MSG(bridge.js_error_count() == 0u, bridge.last_error());
    bridge.shutdown();
    std::printf("[TEST] Wave 11 B11a (Scene_Load stopSe before playLoad) & B12 (snapForBackground 'S' boost) unit OK\n");
}

} // namespace

int main() {
    test_save_store();
    test_input_form_bridge();
    test_tilemap_emitter();
    test_pixi_bridge_and_extractor_unit();
    test_core_perf_stability_and_ux_units();
    test_hover_trigger11_and_emw_ambient_unit();
    test_scene_transition_input_clear_and_state_unit();
    test_hover_wait_and_diary_pic_filter_unit();
    test_wave7_perf_gc_spin_and_telemetry_unit();
    test_mv_parity_audit_fixes_unit();
    test_universal_pcc_hitpoint_and_manual_cum_unit();
    test_ux_flags_ambient_skill_fallback_reload_and_menko_unit();
    test_wave11_load_se_silence_and_snap_boost_unit();
    test_real_game_boot_and_features();
    std::printf("[TEST] All MvRuntimeTests passed!\n");
    return 0;
}
