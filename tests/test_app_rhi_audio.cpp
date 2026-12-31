#include "app/MvAudrenSink.hpp"
#include "app/MvDeko3dRenderer.hpp"
#include "audio/AudioDecoder.hpp"
#include "audio/AudrenMixer.hpp"
#include "mv/MvCanvas2D.hpp"
#include "mv/MvSaveStore.hpp"
#include "mv/MvTypes.hpp"
#include "rhi/Deko3dBackend.hpp"
#include "rhi/Types2D.hpp"
#include "ui/Theme.hpp"
#include "vfs/MvImageDecoder.hpp"
#include "vfs/RpgmvVfs.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <unistd.h>
#include <vector>

#define TEST_CHECK(expr)                                                               \
    do {                                                                               \
        if (!(expr)) {                                                                 \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);     \
            std::abort();                                                              \
        }                                                                              \
    } while (0)

namespace {

using namespace winter;

void append_le16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

void append_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

void append_tag(std::vector<std::uint8_t>& out, const char tag[4]) {
    out.insert(out.end(), tag, tag + 4);
}

std::vector<std::uint8_t> make_wav_pcm16(int sample_rate, int channels, std::uint32_t frames) {
    const std::uint32_t block = static_cast<std::uint32_t>(channels) * 2u;
    const std::uint32_t payload = frames * block;
    std::vector<std::uint8_t> wav;
    wav.reserve(44u + payload);
    append_tag(wav, "RIFF");
    append_le32(wav, 36u + payload);
    append_tag(wav, "WAVE");
    append_tag(wav, "fmt ");
    append_le32(wav, 16u);
    append_le16(wav, 1u); // PCM
    append_le16(wav, static_cast<std::uint16_t>(channels));
    append_le32(wav, static_cast<std::uint32_t>(sample_rate));
    append_le32(wav, static_cast<std::uint32_t>(sample_rate) * block);
    append_le16(wav, static_cast<std::uint16_t>(block));
    append_le16(wav, 16u);
    append_tag(wav, "data");
    append_le32(wav, payload);
    for (std::uint32_t f = 0u; f < frames; ++f) {
        const std::int16_t s = static_cast<std::int16_t>(f & 0x7FFFu);
        for (int c = 0; c < channels; ++c) {
            append_le16(wav, static_cast<std::uint16_t>(s));
        }
    }
    return wav;
}

mv::MvDrawCmd make_rect_quad(mv::SurfaceId sid, float x, float y, float w, float h,
                             mv::MvSamplerMode sampler, bool repeat = false,
                             float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f) {
    mv::MvDrawCmd cmd{};
    cmd.kind = mv::MvDrawCmdKind::Quad;
    cmd.shader = mv::MvShaderKind::Quad;
    cmd.blend = mv::MvBlendMode::Normal;
    cmd.sampler = sampler;
    cmd.surface = sid;
    cmd.is_solid = (sid == 0u);
    cmd.pos_xy[0] = x;     cmd.pos_xy[1] = y;
    cmd.pos_xy[2] = x + w; cmd.pos_xy[3] = y;
    cmd.pos_xy[4] = x + w; cmd.pos_xy[5] = y + h;
    cmd.pos_xy[6] = x;     cmd.pos_xy[7] = y + h;
    cmd.uv_xy[0] = u0; cmd.uv_xy[1] = v0;
    cmd.uv_xy[2] = u1; cmd.uv_xy[3] = v0;
    cmd.uv_xy[4] = u1; cmd.uv_xy[5] = v1;
    cmd.uv_xy[6] = u0; cmd.uv_xy[7] = v1;
    cmd.uv_clamp[0] = 0.0f; cmd.uv_clamp[1] = 0.0f;
    cmd.uv_clamp[2] = 1.0f; cmd.uv_clamp[3] = 1.0f;
    cmd.uv_repeat = repeat;
    return cmd;
}

std::string find_clean_sample_dir() {
    std::vector<std::string> candidates = {
        "样本/clean_v104",
        "../样本/clean_v104",
        "../../样本/clean_v104",
    };
#ifdef WINTER_SOURCE_DIR
    candidates.push_back(std::string(WINTER_SOURCE_DIR) + "/样本/clean_v104");
#endif
    for (const std::string& c : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::path(c) / "data" / "System.json", ec)) {
            return c;
        }
    }
    return {};
}

// 1. Deko3dBackend Phase 3 extensions: clear=false rebind, ClearRect, src_premultiplied,
//    h<=8 OneGob narrow HUD bar fix, and counter reset on re-init.
void test_deko3d_phase3_extensions() {
    rhi::Deko3dBackend rhi;
    std::string err;
    TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, true, err));
    TEST_CHECK(rhi.mv_clear_rect_draw_count() == 0u);
    TEST_CHECK(rhi.mv_premul_draw_count() == 0u);
    TEST_CHECK(rhi.rt_noclear_rebind_count() == 0u);

    const ui::ThemePalette pal = ui::ThemePalette::dark();
    const rhi::TextureHandle rt = rhi.create_render_target(1280, 688, /*dynamic_lru=*/false);
    TEST_CHECK(rt != 0u);
    TEST_CHECK(!rhi.uses_one_gob_tile_fix(rt));

    // Narrow HUD bar (h <= 8) must engage OneGob tile fix automatically
    std::vector<std::uint8_t> hud_bar(128u * 6u * 4u, 0xFFu);
    const rhi::TextureHandle bar_tex =
        rhi.create_texture(128, 6, rhi::TextureFormat::RGBA8, hud_bar.data(), /*dynamic_lru=*/true);
    TEST_CHECK(bar_tex != 0u);
    TEST_CHECK(rhi.uses_one_gob_tile_fix(bar_tex));

    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    rhi.begin_game_canvas(745.0f, 400.0f, pal.black_pure, /*clear=*/true);
    rhi.begin_render_target(rt, 745.0f, 400.0f, pal.transparent, /*clear=*/true);
    rhi.clear_render_target_rect(rhi::RectF{12.0f, 18.0f, 120.0f, 64.0f}, pal.transparent);
    // Empty clear rect must be safely ignored.
    rhi.clear_render_target_rect(rhi::RectF{10.0f, 10.0f, 0.0f, 20.0f}, pal.transparent);

    // Rebind scene_cur_ with clear=false and composite premultiplied RT with Quad & Tone shaders.
    rhi.begin_game_canvas(745.0f, 400.0f, pal.transparent, /*clear=*/false);

    rhi::MvQuadParams q{};
    q.shader = rhi::MvShaderKind::Quad;
    q.blend = rhi::MvBlend::Normal;
    q.filter = rhi::SamplerFilter::Linear;
    q.tex = rt;
    q.pos_xy[2] = 745.0f; q.pos_xy[4] = 745.0f; q.pos_xy[5] = 400.0f; q.pos_xy[7] = 400.0f;
    q.uv_xy[2] = 1.0f;    q.uv_xy[4] = 1.0f;    q.uv_xy[5] = 1.0f;    q.uv_xy[7] = 1.0f;
    q.src_premultiplied = true;
    rhi.draw_mv_quad(q);

    rhi::MvQuadParams tq = q;
    tq.shader = rhi::MvShaderKind::Tone;
    tq.color_matrix = rhi::ColorMatrix45::tone(20.0f, -10.0f, 5.0f);
    tq.matrix_mix = 1.0f;
    rhi.draw_mv_quad(tq);

    // Rebind RT with clear=false as well.
    rhi.begin_render_target(rt, 745.0f, 400.0f, pal.transparent, /*clear=*/false);
    rhi.end_render_target();
    rhi.end_game_canvas();
    rhi.present_game_canvas_fit();
    rhi.end_frame();

    TEST_CHECK(rhi.rt_noclear_rebind_count() == 2u);
    TEST_CHECK(rhi.mv_clear_rect_draw_count() == 1u);
    TEST_CHECK(rhi.mv_premul_draw_count() == 2u);
    TEST_CHECK(rhi.mv_tone_draw_count() == 1u);
    TEST_CHECK(rhi.missing_texture_draw_count() == 0u);

    rhi.destroy_texture(bar_tex);
    rhi.destroy_texture(rt);
    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);
    rhi.shutdown();

    // Re-init must reset all Phase 3 diagnostic counters to 0.
    TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, true, err));
    TEST_CHECK(rhi.rt_noclear_rebind_count() == 0u);
    TEST_CHECK(rhi.mv_clear_rect_draw_count() == 0u);
    TEST_CHECK(rhi.mv_premul_draw_count() == 0u);
    rhi.shutdown();
}

// 2. MvDeko3dRenderer: dual samplers, TilingSprite subdivision, surface cache dirty/resize, cursor.
void test_mv_deko3d_renderer_samplers_and_tiling() {
    rhi::Deko3dBackend rhi;
    std::string err;
    TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, true, err));

    const ui::ThemePalette pal = ui::ThemePalette::dark();
    app::MvDeko3dRenderer renderer;
    TEST_CHECK(renderer.init(rhi, pal));
    TEST_CHECK(renderer.is_initialized());

    std::vector<std::uint8_t> pix1(64u * 64u * 4u, 0xCCu);
    std::vector<std::uint8_t> pix2(128u * 96u * 4u, 0x88u);

    mv::MvRenderFrame frame{};
    frame.width = mv::kMvLogicalW;
    frame.height = mv::kMvLogicalH;
    frame.clear_color = pal.black_pure;
    frame.surfaces.insert_or_assign(1u, mv::MvSurfaceView{1u, 1u, 64, 64, pix1.data()});
    frame.surfaces.insert_or_assign(2u, mv::MvSurfaceView{2u, 1u, 128, 96, pix2.data()});

    // Nearest tilemap quad
    frame.commands.push_back(make_rect_quad(1u, 0.0f, 0.0f, 64.0f, 64.0f, mv::MvSamplerMode::Nearest));
    // Linear standing CG quad
    frame.commands.push_back(make_rect_quad(2u, 80.0f, 10.0f, 128.0f, 96.0f, mv::MvSamplerMode::Linear));
    // TilingSprite forward: u in [0.25, 2.25] (3 slices) x v in [0.0, 1.5] (2 slices) = 6 subquads
    frame.commands.push_back(make_rect_quad(2u, 0.0f, 0.0f, 745.0f, 400.0f, mv::MvSamplerMode::Linear,
                                            /*repeat=*/true, 0.25f, 0.0f, 2.25f, 1.5f));
    // TilingSprite reversed & negative: u in [1.25, -0.25] (3 slices) x v in [-0.5, 0.5] (2 slices) = 6
    frame.commands.push_back(make_rect_quad(2u, 0.0f, 0.0f, 200.0f, 100.0f, mv::MvSamplerMode::Linear,
                                            /*repeat=*/true, 1.25f, -0.5f, -0.25f, 0.5f));
    // Extreme UV span capped at kMaxTilesPerAxis (64) x 2 = 128 subquads (zero hang / OOM)
    frame.commands.push_back(make_rect_quad(2u, 0.0f, 0.0f, 745.0f, 400.0f, mv::MvSamplerMode::Linear,
                                            /*repeat=*/true, 0.0f, 0.0f, 200.0f, 2.0f));

    app::CursorRenderState cursor{};
    cursor.visible = true;
    cursor.icon_index = 5;
    cursor.logical_x = 120.0f;
    cursor.logical_y = 80.0f;

    // Frame 1: initial upload + dual sampler + tiling + fallback cursor
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    TEST_CHECK(renderer.render_frame(frame, cursor));
    rhi.end_frame();

    TEST_CHECK(renderer.stats().frames_rendered == 1u);
    TEST_CHECK(renderer.stats().texture_uploads == 2u);
    TEST_CHECK(renderer.stats().texture_reuses == 0u);
    TEST_CHECK(renderer.stats().tiled_subquads == (6u + 6u + 128u));
    TEST_CHECK(renderer.stats().cursor_draws == 1u);
    TEST_CHECK(rhi.nearest_draw_count() > 0u);
    TEST_CHECK(rhi.linear_draw_count() > 0u);
    TEST_CHECK(rhi.missing_texture_draw_count() == 0u);

    // Frame 2: unchanged dirty_gen -> 0 uploads, 2 reuses; hidden cursor -> cursor_draws unchanged
    cursor.visible = false;
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    TEST_CHECK(renderer.render_frame(frame, cursor));
    rhi.end_frame();
    TEST_CHECK(renderer.stats().texture_uploads == 2u);
    TEST_CHECK(renderer.stats().texture_reuses == 2u);
    TEST_CHECK(renderer.stats().cursor_draws == 1u);

    // Frame 3: dirty_gen bumped on surface 1 -> 1 upload, 1 reuse
    frame.surfaces.at(1u).dirty_gen = 2u;
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    TEST_CHECK(renderer.render_frame(frame, cursor));
    rhi.end_frame();
    TEST_CHECK(renderer.stats().texture_uploads == 3u);
    TEST_CHECK(renderer.stats().texture_reuses == 3u);

    // Frame 4: resize surface 1 (64x64 -> 96x64) -> recreate + upload
    std::vector<std::uint8_t> pix1_wide(96u * 64u * 4u, 0xEEu);
    frame.surfaces.insert_or_assign(1u, mv::MvSurfaceView{1u, 3u, 96, 64, pix1_wide.data()});
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    TEST_CHECK(renderer.render_frame(frame, cursor));
    rhi.end_frame();
    TEST_CHECK(renderer.stats().texture_uploads == 4u);
    TEST_CHECK(rhi.missing_texture_draw_count() == 0u);

    renderer.shutdown();
    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);
    rhi.shutdown();
}

// 2b. MvCanvas2D dirty-rect partial strided direct upload (<60% subrect vs >=60% full),
//     GPU zero-copy hold_previous_frame, 5-cursor MousePointerExtend map, and 1px dark cursor halo.
void test_mv_deko3d_renderer_dirty_rect_and_cursor_halo() {
    // Exact MousePointerExtend url1..url5 mapping verification (non-sequential url2=icon3, url3=icon2)
    TEST_CHECK(app::MvDeko3dRenderer::kCursorIconCount == 5);
    TEST_CHECK(app::MvDeko3dRenderer::cursor_virtual_path(1) == "img/pictures/icon.png");
    TEST_CHECK(app::MvDeko3dRenderer::cursor_virtual_path(2) == "img/pictures/icon3.png");
    TEST_CHECK(app::MvDeko3dRenderer::cursor_virtual_path(3) == "img/pictures/icon2.png");
    TEST_CHECK(app::MvDeko3dRenderer::cursor_virtual_path(4) == "img/pictures/icon4.png");
    TEST_CHECK(app::MvDeko3dRenderer::cursor_virtual_path(5) == "img/pictures/icon5.png");
    TEST_CHECK(app::MvDeko3dRenderer::cursor_virtual_path(0) == "img/pictures/icon.png");
    TEST_CHECK(app::MvDeko3dRenderer::cursor_virtual_path(99) == "img/pictures/icon.png");

    rhi::Deko3dBackend rhi;
    std::string err;
    TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, true, err));

    const ui::ThemePalette pal = ui::ThemePalette::dark();
    app::MvDeko3dRenderer renderer;
    TEST_CHECK(renderer.init(rhi, pal));
    const app::CursorRenderState no_cursor{};

    mv::MvCanvas2D canvas(300u, 512, 512);
    auto render_canvas = [&]() {
        mv::MvRenderFrame frame{};
        frame.width = mv::kMvLogicalW;
        frame.height = mv::kMvLogicalH;
        frame.clear_color = pal.black_pure;
        frame.surfaces.insert_or_assign(canvas.id(), canvas.view());
        frame.commands.push_back(
            make_rect_quad(canvas.id(), 0.0f, 0.0f, 512.0f, 400.0f, mv::MvSamplerMode::Linear));
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(frame, no_cursor));
        rhi.end_frame();
    };

    // Frame 1: initial full texture create + upload
    render_canvas();
    TEST_CHECK(renderer.stats().texture_uploads == 1u);
    TEST_CHECK(renderer.stats().subrect_uploads == 0u);

    // Frame 2: small 32x24 dirty edit (< 60% of 512x512) -> tight zero-scratch strided direct upload
    canvas.begin_frame_epoch();
    canvas.set_fill_color(pal.white_pure);
    canvas.fill_rect(10.0f, 12.0f, 32.0f, 24.0f);
    render_canvas();
    TEST_CHECK(renderer.stats().texture_uploads == 2u);
    TEST_CHECK(renderer.stats().subrect_uploads == 1u);
    TEST_CHECK(renderer.stats().subrect_bytes == 32u * 24u * 4u);
    TEST_CHECK(rhi.direct_subrect_uploads() == 1u);
    TEST_CHECK(rhi.frame_upload_count() == 1u);
    TEST_CHECK(rhi.frame_upload_bytes() == 32u * 24u * 4u);

    // Frame 3: large 450x450 dirty edit (> 60% of 512x512) -> falls back to full upload
    canvas.begin_frame_epoch();
    canvas.fill_rect(0.0f, 0.0f, 450.0f, 450.0f);
    render_canvas();
    TEST_CHECK(renderer.stats().texture_uploads == 3u);
    TEST_CHECK(renderer.stats().subrect_uploads == 1u);

    // Frame 4: GPU-resident zero-copy hold_previous_frame (no clear, no uploads, no cursor redraw,
    // strictly 1 Nearest present_game_canvas_fit blit reusing scene_cur_ in VRAM).
    {
        const std::uint64_t up_before = renderer.stats().texture_uploads;
        const std::uint64_t cur_before = renderer.stats().cursor_draws;
        const std::uint64_t lin_before = rhi.linear_draw_count();
        const std::uint64_t near_before = rhi.nearest_draw_count();
        mv::MvRenderFrame held{};
        held.hold_previous_frame = true;
        const app::CursorRenderState vis_cur{true, 1, 200.0f, 150.0f};
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(held, vis_cur));
        rhi.end_frame();
        TEST_CHECK(renderer.stats().held_frames == 1u);
        TEST_CHECK(renderer.stats().frames_rendered == 4u);
        TEST_CHECK(renderer.stats().texture_uploads == up_before);
        TEST_CHECK(renderer.stats().cursor_draws == cur_before);
        TEST_CHECK(rhi.linear_draw_count() == lin_before);
        TEST_CHECK(rhi.nearest_draw_count() == near_before + 1u);
        TEST_CHECK(rhi.frame_upload_count() == 0u);
    }

    renderer.shutdown();
    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);
    rhi.shutdown();

    // 1px dark cursor halo contrast check over pure white (255, 255, 255)
    vfs::RgbaImage arrow{};
    arrow.width = 8;
    arrow.height = 8;
    arrow.rgba.assign(8u * 8u * 4u, 0u);
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x <= y; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * 8u + static_cast<std::size_t>(x)) * 4u;
            arrow.rgba[idx + 0u] = 255u;
            arrow.rgba[idx + 1u] = 255u;
            arrow.rgba[idx + 2u] = 255u;
            arrow.rgba[idx + 3u] = 255u;
        }
    }
    vfs::RgbaImage outlined{};
    app::MvDeko3dRenderer::bake_cursor_outline_1px(arrow, pal.cursor_halo, outlined);
    TEST_CHECK(outlined.width == 10 && outlined.height == 10);
    // Original (0,0) white tip lives at (1,1) (preserving -1px hotspot offset)
    const std::size_t tip_idx = (1u * 10u + 1u) * 4u;
    TEST_CHECK(outlined.rgba[tip_idx + 0u] == 255u && outlined.rgba[tip_idx + 3u] == 255u);
    // Adjacent halo pixel at (0,1) must be opaque dark outline with luminance < 80 over pure white
    const std::size_t halo_idx = (1u * 10u + 0u) * 4u;
    const float a = static_cast<float>(outlined.rgba[halo_idx + 3u]) / 255.0f;
    TEST_CHECK(a > 0.85f);
    const float cr = static_cast<float>(outlined.rgba[halo_idx + 0u]) * a + 255.0f * (1.0f - a);
    const float cg = static_cast<float>(outlined.rgba[halo_idx + 1u]) * a + 255.0f * (1.0f - a);
    const float cb = static_cast<float>(outlined.rgba[halo_idx + 2u]) * a + 255.0f * (1.0f - a);
    const float luma = 0.299f * cr + 0.587f * cg + 0.114f * cb;
    TEST_CHECK(luma < 80.0f);
}

// 3. MvDeko3dRenderer: nested PushLayer/ClearRect/PopLayer, 720p<->1080p dock resize, unbalanced recovery.
void test_mv_deko3d_renderer_layers_and_dock_resize() {
    rhi::Deko3dBackend rhi;
    std::string err;
    TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, true, err));

    const ui::ThemePalette pal = ui::ThemePalette::dark();
    app::MvDeko3dRenderer renderer;
    TEST_CHECK(renderer.init(rhi, pal));

    std::vector<std::uint8_t> pix(64u * 64u * 4u, 0xAAu);
    mv::MvRenderFrame frame{};
    frame.width = mv::kMvLogicalW;
    frame.height = mv::kMvLogicalH;
    frame.clear_color = pal.black_pure;
    frame.surfaces.insert_or_assign(10u, mv::MvSurfaceView{10u, 1u, 64, 64, pix.data()});

    // Outer layer (ToneFilter) + inner layer (WindowLayer ClearRect)
    mv::MvDrawCmd push{};
    push.kind = mv::MvDrawCmdKind::PushLayer;

    mv::MvDrawCmd clr{};
    clr.kind = mv::MvDrawCmdKind::ClearRect;
    clr.clip_rect = rhi::RectF{40.0f, 30.0f, 200.0f, 100.0f};

    mv::MvDrawCmd pop_inner{};
    pop_inner.kind = mv::MvDrawCmdKind::PopLayer;
    pop_inner.shader = mv::MvShaderKind::Quad;
    pop_inner.blend = mv::MvBlendMode::Normal;

    mv::MvDrawCmd pop_outer{};
    pop_outer.kind = mv::MvDrawCmdKind::PopLayer;
    pop_outer.shader = mv::MvShaderKind::Tone;
    pop_outer.blend = mv::MvBlendMode::Normal;
    pop_outer.color_matrix = rhi::ColorMatrix45::saturation(-128.0f);
    pop_outer.matrix_mix = 1.0f;

    frame.commands.push_back(make_rect_quad(10u, 0.0f, 0.0f, 745.0f, 400.0f, mv::MvSamplerMode::Linear));
    frame.commands.push_back(push);
    frame.commands.push_back(make_rect_quad(10u, 20.0f, 20.0f, 300.0f, 200.0f, mv::MvSamplerMode::Linear));
    frame.commands.push_back(push);
    frame.commands.push_back(make_rect_quad(10u, 30.0f, 25.0f, 220.0f, 120.0f, mv::MvSamplerMode::Linear));
    frame.commands.push_back(clr);
    frame.commands.push_back(pop_inner);
    frame.commands.push_back(pop_outer);

    const app::CursorRenderState no_cursor{};
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    TEST_CHECK(renderer.render_frame(frame, no_cursor));
    rhi.end_frame();

    TEST_CHECK(rhi.scene_physical_width() == 1280u);
    TEST_CHECK(rhi.scene_physical_height() == 688u);
    TEST_CHECK(renderer.stats().layer_pushes == 2u);
    TEST_CHECK(renderer.stats().clear_rects == 1u);
    TEST_CHECK(renderer.layer_rt_pool_size() == 2u);
    TEST_CHECK(rhi.rt_noclear_rebind_count() == 2u);
    TEST_CHECK(rhi.mv_clear_rect_draw_count() == 1u);
    TEST_CHECK(rhi.mv_premul_draw_count() == 2u);
    TEST_CHECK(rhi.mv_tone_draw_count() == 1u);
    TEST_CHECK(rhi.missing_texture_draw_count() == 0u);

    // Hot-switch to docked 1080p: layer RTs must transparently resize to 1920x1032
    rhi.set_display_crop(1920, 1080);
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    TEST_CHECK(renderer.render_frame(frame, no_cursor));
    rhi.end_frame();
    TEST_CHECK(rhi.scene_physical_width() == 1920u);
    TEST_CHECK(rhi.scene_physical_height() == 1032u);
    TEST_CHECK(rhi.rt_noclear_rebind_count() == 4u);
    TEST_CHECK(rhi.mv_premul_draw_count() == 4u);
    TEST_CHECK(rhi.missing_texture_draw_count() == 0u);

    // Unbalanced PushLayer defensive recovery: must rebind scene_cur_ before end_game_canvas()
    mv::MvRenderFrame unbal{};
    unbal.width = mv::kMvLogicalW;
    unbal.height = mv::kMvLogicalH;
    unbal.clear_color = pal.black_pure;
    unbal.commands.push_back(push);
    const std::uint64_t noclear_before = rhi.rt_noclear_rebind_count();
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    TEST_CHECK(renderer.render_frame(unbal, no_cursor));
    rhi.end_frame();
    TEST_CHECK(rhi.rt_noclear_rebind_count() == noclear_before + 1u);

    renderer.shutdown();
    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);
    rhi.shutdown();
}

// 4. MvDeko3dRenderer: oversized Parallax_01c (2493x2600) / Desert2 (3326x700) / firework (960x2688)
//    chunked uploads, Full-RAM 320 MiB vs Applet 64 MiB LRU, 3600f retention & >75% VRAM 180f prune.
void test_mv_deko3d_renderer_oversized_lru_and_prune() {
    // 4a. Full-RAM 320 MiB cap + oversized 960x2688 & 2493x2600 & 3326x700 adaptive chunked upload
    {
        rhi::Deko3dBackend rhi;
        std::string err;
        TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/true, err));
        TEST_CHECK(rhi.dynamic_vram_cap_bytes() == rhi::Deko3dBackend::kFullDynamicVramCapBytes);
        TEST_CHECK(rhi.dynamic_vram_cap_bytes() == 320u * 1024u * 1024u);

        const ui::ThemePalette pal = ui::ThemePalette::dark();
        app::MvDeko3dRenderer renderer;
        TEST_CHECK(renderer.init(rhi, pal));
        const app::CursorRenderState no_cursor{};

        std::vector<std::uint8_t> tall(960u * 2688u * 4u, 0x77u);
        std::vector<std::uint8_t> wide(3326u * 700u * 4u, 0x55u);
        mv::MvRenderFrame f{};
        f.width = mv::kMvLogicalW;
        f.height = mv::kMvLogicalH;
        f.clear_color = pal.black_pure;
        f.surfaces.insert_or_assign(500u, mv::MvSurfaceView{500u, 1u, 960, 2688, tall.data()});
        f.surfaces.insert_or_assign(501u, mv::MvSurfaceView{501u, 1u, 3326, 700, wide.data()});
        f.commands.push_back(make_rect_quad(500u, 0.0f, 0.0f, 192.0f, 192.0f, mv::MvSamplerMode::Linear));
        f.commands.push_back(make_rect_quad(501u, 0.0f, 0.0f, 745.0f, 400.0f, mv::MvSamplerMode::Linear));

        for (int i = 0; i < 6; ++i) {
            TEST_CHECK(rhi.begin_frame(pal.black_pure));
            TEST_CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
        }
        TEST_CHECK(rhi.pending_upload_count() == 0u);
        TEST_CHECK(rhi.max_upload_chunk_rows() > 0u);
        TEST_CHECK(rhi.max_upload_chunk_rows() <= rhi::Deko3dBackend::kMaxUploadChunkRows);
        TEST_CHECK(rhi.missing_texture_draw_count() == 0u);

        renderer.shutdown();
        rhi.wait_idle();
        TEST_CHECK(rhi.live_textures() == 0u);
        rhi.shutdown();
    }

    // 4b..4d. Applet 64 MiB LRU recreation + 3600f retention + >75% VRAM pressure 180f prune
    rhi::Deko3dBackend rhi;
    std::string err;
    TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/false, err));
    TEST_CHECK(rhi.dynamic_vram_cap_bytes() == rhi::Deko3dBackend::kAppletDynamicVramCapBytes);

    const ui::ThemePalette pal = ui::ThemePalette::dark();
    app::MvDeko3dRenderer renderer;
    TEST_CHECK(renderer.init(rhi, pal));
    const app::CursorRenderState no_cursor{};

    // 4b. Applet 64 MiB dynamic VRAM LRU eviction & transparent recreation by MvDeko3dRenderer
    {
        // Each 2048x1024 RGBA8 surface = 8 MiB. Rendering 10 distinct surfaces across 10 frames
        // totals 80 MiB > 64 MiB Applet cap -> triggers Deko3D LRU eviction of surface #1.
        std::vector<std::uint8_t> big_pix(2048u * 1024u * 4u, 0x42u);
        for (mv::SurfaceId sid = 1u; sid <= 10u; ++sid) {
            mv::MvRenderFrame f{};
            f.width = mv::kMvLogicalW;
            f.height = mv::kMvLogicalH;
            f.clear_color = pal.black_pure;
            f.surfaces.insert_or_assign(sid, mv::MvSurfaceView{sid, 1u, 2048, 1024, big_pix.data()});
            f.commands.push_back(make_rect_quad(sid, 0.0f, 0.0f, 100.0f, 100.0f, mv::MvSamplerMode::Linear));
            TEST_CHECK(rhi.begin_frame(pal.black_pure));
            TEST_CHECK(renderer.render_frame(f, no_cursor));
            rhi.end_frame();
            TEST_CHECK(rhi.dynamic_vram_bytes() <= rhi.dynamic_vram_cap_bytes());
        }
        TEST_CHECK(rhi.total_lru_evictions() > 0u);

        // Re-requesting evicted surface #1 must trigger automatic recreation (zero missing draws)
        mv::MvRenderFrame revisit{};
        revisit.width = mv::kMvLogicalW;
        revisit.height = mv::kMvLogicalH;
        revisit.clear_color = pal.black_pure;
        revisit.surfaces.insert_or_assign(1u, mv::MvSurfaceView{1u, 1u, 2048, 1024, big_pix.data()});
        revisit.commands.push_back(make_rect_quad(1u, 0.0f, 0.0f, 100.0f, 100.0f, mv::MvSamplerMode::Linear));
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(revisit, no_cursor));
        rhi.end_frame();

        TEST_CHECK(renderer.stats().texture_recreations > 0u);
        TEST_CHECK(rhi.dynamic_vram_bytes() <= rhi.dynamic_vram_cap_bytes());
        TEST_CHECK(rhi.missing_texture_draw_count() == 0u);
    }

    renderer.clear_caches();
    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);

    // 4c. Low-VRAM 3600-frame retention (never evicts at 200f, prunes after 3600f)
    {
        std::vector<std::uint8_t> small_pix(64u * 64u * 4u, 0x99u);
        mv::MvRenderFrame one{};
        one.width = mv::kMvLogicalW;
        one.height = mv::kMvLogicalH;
        one.clear_color = pal.black_pure;
        one.surfaces.insert_or_assign(42u, mv::MvSurfaceView{42u, 1u, 64, 64, small_pix.data()});
        one.commands.push_back(make_rect_quad(42u, 0.0f, 0.0f, 64.0f, 64.0f, mv::MvSamplerMode::Linear));
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(one, no_cursor));
        rhi.end_frame();

        const std::uint64_t prunes_before = renderer.stats().idle_prunes;
        mv::MvRenderFrame empty{};
        empty.width = mv::kMvLogicalW;
        empty.height = mv::kMvLogicalH;
        empty.clear_color = pal.black_pure;
        for (std::uint64_t i = 0u; i < 200u; ++i) {
            TEST_CHECK(rhi.begin_frame(pal.black_pure));
            TEST_CHECK(renderer.render_frame(empty, no_cursor));
            rhi.end_frame();
        }
        TEST_CHECK(renderer.stats().idle_prunes == prunes_before);
        TEST_CHECK(renderer.cached_surface_count() == 1u);

        for (std::uint64_t i = 200u; i < app::MvDeko3dRenderer::kSurfaceIdlePruneFrames + 2u; ++i) {
            TEST_CHECK(rhi.begin_frame(pal.black_pure));
            TEST_CHECK(renderer.render_frame(empty, no_cursor));
            rhi.end_frame();
        }
        TEST_CHECK(renderer.stats().idle_prunes == prunes_before + 1u);
        TEST_CHECK(renderer.cached_surface_count() == 0u);
    }

    // 4d. High-VRAM (>75% of 64 MiB = 48 MiB) tightens idle prune window to 180 frames
    {
        std::vector<std::uint8_t> big_pix(2048u * 1024u * 4u, 0x33u); // 8 MiB each
        mv::MvRenderFrame all7{};
        all7.width = mv::kMvLogicalW;
        all7.height = mv::kMvLogicalH;
        all7.clear_color = pal.black_pure;
        for (mv::SurfaceId sid = 1u; sid <= 7u; ++sid) {
            all7.surfaces.insert_or_assign(sid, mv::MvSurfaceView{sid, 1u, 2048, 1024, big_pix.data()});
            all7.commands.push_back(make_rect_quad(sid, 0.0f, 0.0f, 64.0f, 64.0f, mv::MvSamplerMode::Linear));
        }
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(all7, no_cursor));
        rhi.end_frame();
        TEST_CHECK(rhi.dynamic_vram_bytes() > (rhi.dynamic_vram_cap_bytes() * 3u) / 4u);

        mv::MvRenderFrame keep6{};
        keep6.width = mv::kMvLogicalW;
        keep6.height = mv::kMvLogicalH;
        keep6.clear_color = pal.black_pure;
        for (mv::SurfaceId sid = 1u; sid <= 6u; ++sid) {
            keep6.surfaces.insert_or_assign(sid, mv::MvSurfaceView{sid, 1u, 2048, 1024, big_pix.data()});
            keep6.commands.push_back(make_rect_quad(sid, 0.0f, 0.0f, 64.0f, 64.0f, mv::MvSamplerMode::Linear));
        }
        const std::uint64_t prunes_before = renderer.stats().idle_prunes;
        for (std::uint64_t i = 0u; i < app::MvDeko3dRenderer::kSurfacePressureIdlePruneFrames + 2u; ++i) {
            TEST_CHECK(rhi.begin_frame(pal.black_pure));
            TEST_CHECK(renderer.render_frame(keep6, no_cursor));
            rhi.end_frame();
        }
        TEST_CHECK(renderer.stats().idle_prunes == prunes_before + 1u);
        TEST_CHECK(renderer.cached_surface_count() == 6u);
    }

    renderer.shutdown();
    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);
    rhi.shutdown();
}

// 5. MvAudrenSink: synthetic VFS overlay test for BGM/BGS/ME/SE routing, 100% volume passthrough,
//    pitch clamping, fade_in/fade_out + tick(), 25-SE eviction + short fade_out, and safe shutdown.
void test_mv_audren_sink_synthetic() {
    namespace fs = std::filesystem;
    const fs::path tmp_root =
        fs::temp_directory_path() / ("winter_test_audren_sink_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root / "data", ec);
    {
        std::ofstream ofs(tmp_root / "data" / "System.json");
        ofs << R"({"gameTitle":"WinterTest","encryptionKey":""})";
    }

    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK(vfs.mount(tmp_root.string(), err));
    vfs.set_memory_overlay("audio/bgm/ThemeA.ogg", make_wav_pcm16(44100, 2, 44100u));
    vfs.set_memory_overlay("audio/bgs/Wind.ogg", make_wav_pcm16(48000, 2, 48000u));
    vfs.set_memory_overlay("audio/me/Fanfare.ogg", make_wav_pcm16(32000, 1, 32000u));
    vfs.set_memory_overlay("audio/se/Click.ogg", make_wav_pcm16(22050, 1, 22050u));

    audio::AudrenMixer mixer;
    TEST_CHECK(mixer.init());

    app::MvAudrenSink sink;
    TEST_CHECK(sink.init(mixer, vfs));

    // 5a. BGM onto HW Voice 0 + 100% MV volume passthrough + pitch clamp + stereo pan balance
    {
        float l = 0.0f, r = 0.0f;
        audio::AudrenMixer::compute_pan_gains(0.0f, l, r);
        TEST_CHECK(std::fabs(l - 1.0f) < 1e-6f && std::fabs(r - 1.0f) < 1e-6f);
        audio::AudrenMixer::compute_pan_gains(-1.0f, l, r);
        TEST_CHECK(std::fabs(l - 1.0f) < 1e-6f && std::fabs(r - 0.0f) < 1e-6f);
        audio::AudrenMixer::compute_pan_gains(1.0f, l, r);
        TEST_CHECK(std::fabs(l - 0.0f) < 1e-6f && std::fabs(r - 1.0f) < 1e-6f);
        audio::AudrenMixer::compute_pan_gains(-0.5f, l, r);
        TEST_CHECK(std::fabs(l - 1.0f) < 1e-6f && std::fabs(r - 0.5f) < 1e-6f);
        audio::AudrenMixer::compute_pan_gains(0.5f, l, r);
        TEST_CHECK(std::fabs(l - 0.5f) < 1e-6f && std::fabs(r - 1.0f) < 1e-6f);
        audio::AudrenMixer::compute_pan_gains(std::numeric_limits<float>::quiet_NaN(), l, r);
        TEST_CHECK(std::fabs(l - 1.0f) < 1e-6f && std::fabs(r - 1.0f) < 1e-6f);
    }

    const mv::AudioHandle bgm = sink.create_voice("audio/bgm/ThemeA.ogg");
    TEST_CHECK(bgm != 0u);
    TEST_CHECK(sink.is_ready(bgm));
    TEST_CHECK(!sink.is_playing(bgm));

    sink.play(bgm, /*loop=*/true, /*offset_sec=*/0.25, /*volume=*/0.75f, /*pitch=*/1.20f, /*pan=*/-0.6f);
    mixer.flush_pending_for_test();
    TEST_CHECK(sink.stream_open_failures() == 0u);
    TEST_CHECK(sink.is_playing(bgm));
    TEST_CHECK(mixer.is_bgm_playing());
    TEST_CHECK(std::fabs(mixer.bgm_effective_volume() - 0.75f) < 0.01f);
    TEST_CHECK(std::fabs(mixer.bgm_pitch() - 1.20f) < 0.01f);
    TEST_CHECK(std::fabs(mixer.bgm_pan() - (-0.6f)) < 0.01f);
    TEST_CHECK(std::fabs(sink.seek_seconds(bgm) - 0.25) < 0.05);

    // Master volume scaling + set_params pitch/pan clamping
    sink.set_master_volume(0.5f);
    mixer.flush_pending_for_test();
    TEST_CHECK(std::fabs(mixer.bgm_effective_volume() - 0.375f) < 0.01f);

    sink.set_params(bgm, 0.8f, 10.0f, 3.5f); // pitch clamped to kMaxPitch (4.0), pan clamped to +1.0
    mixer.flush_pending_for_test();
    TEST_CHECK(std::fabs(mixer.bgm_effective_volume() - 0.40f) < 0.01f);
    TEST_CHECK(std::fabs(mixer.bgm_pitch() - audio::AudrenMixer::kMaxPitch) < 0.01f);
    TEST_CHECK(std::fabs(mixer.bgm_pan() - 1.0f) < 0.01f);
    sink.set_params(bgm, 0.8f, 1.0f, std::numeric_limits<float>::quiet_NaN()); // NaN pan -> 0.0
    mixer.flush_pending_for_test();
    TEST_CHECK(std::fabs(mixer.bgm_pan()) < 1e-5f);
    sink.set_master_volume(1.0f);

    // 5b. fade_in -> tick progression
    sink.fade_in(bgm, 1.0f);
    mixer.flush_pending_for_test();
    TEST_CHECK(mixer.bgm_effective_volume() < 0.01f);

    std::vector<mv::AudioHandle> finished;
    sink.tick(0.5, finished);
    mixer.flush_pending_for_test();
    TEST_CHECK(finished.empty());
    TEST_CHECK(std::fabs(mixer.bgm_effective_volume() - 0.40f) < 0.02f);

    sink.tick(0.6, finished);
    mixer.flush_pending_for_test();
    TEST_CHECK(finished.empty());
    TEST_CHECK(std::fabs(mixer.bgm_effective_volume() - 0.80f) < 0.02f);

    // 5c. BGS (ch 0..1), ME (ch 2), SE burst (ch 3..22) + pooled channel pan
    const mv::AudioHandle bgs = sink.create_voice("audio/bgs/Wind");
    const mv::AudioHandle me = sink.create_voice("audio/me/Fanfare");
    sink.play(bgs, true, 0.0, 0.6f, 1.0f, -0.4f);
    sink.play(me, false, 0.0, 0.9f, 1.0f, 0.25f);
    mixer.flush_pending_for_test();
    TEST_CHECK(sink.is_playing(bgs));
    TEST_CHECK(sink.is_playing(me));
    TEST_CHECK(mixer.is_channel_active(0));
    TEST_CHECK(mixer.is_channel_active(2));
    TEST_CHECK(std::fabs(mixer.channel_effective_volume(0) - 0.6f) < 0.01f);
    TEST_CHECK(std::fabs(mixer.channel_effective_volume(2) - 0.9f) < 0.01f);
    TEST_CHECK(std::fabs(mixer.channel_pan(0) - (-0.4f)) < 0.01f);
    TEST_CHECK(std::fabs(mixer.channel_pan(2) - 0.25f) < 0.01f);
    sink.set_params(bgs, 0.6f, 1.0f, 0.5f);
    mixer.flush_pending_for_test();
    TEST_CHECK(std::fabs(mixer.channel_pan(0) - 0.5f) < 0.01f);

    // 25-SE simultaneous burst (> 20-slot SE pool 3..22) must:
    //   1. Never evict active BGS (ch 0) or ME (ch 2), and
    //   2. Report the 5 evicted SE handles via tick() `out_finished`.
    std::vector<mv::AudioHandle> se_handles;
    for (int i = 0; i < 25; ++i) {
        const mv::AudioHandle sh = sink.create_voice("audio/se/Click");
        se_handles.push_back(sh);
        sink.play(sh, false, 0.0, 0.5f, 1.0f, 0.0f);
    }
    mixer.flush_pending_for_test();
    TEST_CHECK(sink.stream_open_failures() == 0u);
    TEST_CHECK(sink.is_playing(bgs));
    TEST_CHECK(sink.is_playing(me));

    sink.tick(0.016, finished);
    TEST_CHECK(finished.size() == 5u);
    for (int i = 0; i < 5; ++i) {
        TEST_CHECK(std::find(finished.begin(), finished.end(), se_handles[static_cast<std::size_t>(i)]) !=
                   finished.end());
        TEST_CHECK(!sink.is_playing(se_handles[static_cast<std::size_t>(i)]));
    }

    // Tiny positive fade_out (0 < d <= 1e-4) must stop immediately AND report via tick() `out_finished`
    const mv::AudioHandle tiny_se = se_handles[10];
    TEST_CHECK(sink.is_playing(tiny_se));
    sink.fade_out(tiny_se, 5e-5f);
    TEST_CHECK(!sink.is_playing(tiny_se));
    sink.tick(0.016, finished);
    TEST_CHECK(finished.size() == 1u && finished[0] == tiny_se);

    // Destroying an evicted handle before tick() must NOT emit a stale handle
    const mv::AudioHandle extra_se = sink.create_voice("audio/se/Click");
    sink.play(extra_se, false, 0.0, 0.5f, 1.0f, 0.0f);
    se_handles.push_back(extra_se);
    for (mv::AudioHandle sh : se_handles) {
        sink.destroy_voice(sh);
    }
    mixer.flush_pending_for_test();
    sink.tick(0.016, finished);
    TEST_CHECK(finished.empty());
    TEST_CHECK(sink.live_voice_count() == 3u); // bgm + bgs + me

    // 5d. fade_out completes and reports handle via out_finished
    sink.fade_out(bgs, 0.5f);
    sink.tick(0.25, finished);
    TEST_CHECK(finished.empty());
    sink.tick(0.30, finished);
    mixer.flush_pending_for_test();
    TEST_CHECK(finished.size() == 1u && finished[0] == bgs);
    TEST_CHECK(!sink.is_playing(bgs));

    // 5e. Natural completion detection when mixer channel stops externally (non-looping ME)
    mixer.stop_dwave(2);
    mixer.flush_pending_for_test();
    sink.tick(0.016, finished);
    TEST_CHECK(finished.size() == 1u && finished[0] == me);
    TEST_CHECK(!sink.is_playing(me));

    // 5f. Missing URL increments stream_open_failures cleanly without crashing (both non-looping
    //     SE AND looping BGM/BGS — failed looping opens must release their channel slot cleanly).
    const mv::AudioHandle missing = sink.create_voice("audio/se/DoesNotExist");
    sink.play(missing, false, 0.0, 1.0f, 1.0f, 0.0f);
    mixer.flush_pending_for_test();
    TEST_CHECK(sink.stream_open_failures() == 1u);
    sink.tick(0.016, finished);
    TEST_CHECK(finished.size() == 1u && finished[0] == missing);

    const mv::AudioHandle missing_loop_bgs = sink.create_voice("audio/bgs/MissingLoopBgs");
    sink.play(missing_loop_bgs, /*loop=*/true, 0.0, 0.8f, 1.0f, 0.0f);
    const mv::AudioHandle missing_loop_bgm = sink.create_voice("audio/bgm/MissingLoopBgm");
    sink.play(missing_loop_bgm, /*loop=*/true, 0.0, 0.8f, 1.0f, 0.0f);
    mixer.flush_pending_for_test();
    TEST_CHECK(sink.stream_open_failures() == 3u);
    TEST_CHECK(!sink.is_playing(missing_loop_bgs));
    TEST_CHECK(!sink.is_playing(missing_loop_bgm));

    // tick() must unpin both failed looping voices and report them once (alongside evicted bgm).
    sink.tick(0.016, finished);
    TEST_CHECK(std::find(finished.begin(), finished.end(), missing_loop_bgs) != finished.end());
    TEST_CHECK(std::find(finished.begin(), finished.end(), missing_loop_bgm) != finished.end());
    // Subsequent tick must be clean/idempotent (not repeatedly emitting failed looping handles).
    sink.tick(0.016, finished);
    TEST_CHECK(finished.empty());

    // After failed looping BGS cleanup, channel 0 is immediately reusable by a valid looping BGS.
    const mv::AudioHandle recovered_bgs = sink.create_voice("audio/bgs/Wind");
    sink.play(recovered_bgs, /*loop=*/true, 0.0, 0.7f, 1.0f, -0.25f);
    mixer.flush_pending_for_test();
    TEST_CHECK(sink.is_playing(recovered_bgs));
    TEST_CHECK(mixer.is_channel_active(0));
    TEST_CHECK(std::fabs(mixer.channel_pan(0) - (-0.25f)) < 0.01f);
    sink.tick(0.016, finished);
    TEST_CHECK(finished.empty());

    sink.set_focus_paused(true);
    sink.set_focus_paused(false);

    // Order contract: sink.shutdown() before mixer.shutdown()
    sink.shutdown();
    TEST_CHECK(sink.live_voice_count() == 0u);
    mixer.shutdown();

    fs::remove_all(tmp_root, ec);
}

// 6. Real clean_v104 sample integration (runs when read-only sample exists):
//    - All 5 authentic cursors (`icon.png`, `icon3.png`, `icon2.png`, `icon4.png`, `icon5.png`)
//      with 1px dark halo contrast over white + exact MousePointerExtend slot mapping
//    - Real oversized textures: `Parallax_01c` (2493x2600), `Desert2` (3326x700), `firework` (960x2688)
//      across BOTH Full-RAM (24 MiB staging) and Applet (4 MiB staging) modes
//    - Real `.rpgmvo` assets across all 4 sample rates (22050/32000/44100/48000 Hz), mono/stereo,
//      and Vorbis LOOPSTART/LOOPLENGTH streaming on Core 2 via MvAudrenSink.
void test_real_clean_sample_integration() {
    const std::string sample_dir = find_clean_sample_dir();
    if (sample_dir.empty()) {
        std::printf("[INFO] clean_v104 sample not present; skipping optional real-asset assertions\n");
        return;
    }

    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK(vfs.mount(sample_dir, err));
    TEST_CHECK(vfs.has_key());

    // 6a. All 5 real cursor icons + real Parallax_01c / Desert2 / firework via MvDeko3dRenderer
    {
        vfs::RgbaImage p01c{};
        vfs::RgbaImage desert2{};
        vfs::RgbaImage fw{};
        TEST_CHECK(vfs::load_image_from_vfs(vfs, "img/weather/Parallax_01c.png", p01c, err));
        TEST_CHECK(p01c.width == 2493 && p01c.height == 2600);
        TEST_CHECK(vfs::load_image_from_vfs(vfs, "img/weather/Desert2.png", desert2, err));
        TEST_CHECK(desert2.width == 3326 && desert2.height == 700);
        TEST_CHECK(vfs::load_image_from_vfs(vfs, "img/animations/firework.png", fw, err));
        TEST_CHECK(fw.width == 960 && fw.height == 2688);

        const ui::ThemePalette pal = ui::ThemePalette::dark();

        // Verify ALL 5 authentic pixel cursors decode cleanly and get high-contrast 1px dark halo.
        for (int idx = 1; idx <= app::MvDeko3dRenderer::kCursorIconCount; ++idx) {
            vfs::RgbaImage real_icon{};
            const std::string_view vpath = app::MvDeko3dRenderer::cursor_virtual_path(idx);
            TEST_CHECK(vfs::load_image_from_vfs(vfs, vpath, real_icon, err));
            TEST_CHECK(!real_icon.empty());
            vfs::RgbaImage real_outlined{};
            app::MvDeko3dRenderer::bake_cursor_outline_1px(real_icon, pal.cursor_halo, real_outlined);
            TEST_CHECK(real_outlined.width == real_icon.width + 2);
            TEST_CHECK(real_outlined.height == real_icon.height + 2);
            int dark_halo_pixels = 0;
            for (std::size_t i = 0u; i + 3u < real_outlined.rgba.size(); i += 4u) {
                const float a = static_cast<float>(real_outlined.rgba[i + 3u]) / 255.0f;
                if (a < 0.85f) continue;
                const float cr = static_cast<float>(real_outlined.rgba[i + 0u]) * a + 255.0f * (1.0f - a);
                const float cg = static_cast<float>(real_outlined.rgba[i + 1u]) * a + 255.0f * (1.0f - a);
                const float cb = static_cast<float>(real_outlined.rgba[i + 2u]) * a + 255.0f * (1.0f - a);
                if (0.299f * cr + 0.587f * cg + 0.114f * cb < 80.0f) {
                    ++dark_halo_pixels;
                }
            }
            TEST_CHECK(dark_halo_pixels > 0);
        }

        // Test oversized chunked upload in BOTH Full-RAM (24 MiB staging / 320 MiB VRAM)
        // and Applet (4 MiB staging / 64 MiB VRAM) modes.
        for (bool full_ram : {true, false}) {
            rhi::Deko3dBackend rhi;
            TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, full_ram, err));
            app::MvDeko3dRenderer renderer;
            TEST_CHECK(renderer.init(rhi, pal));
            TEST_CHECK(renderer.load_cursor_icons(vfs));
            TEST_CHECK(renderer.loaded_cursor_count() == 5u);

            mv::MvRenderFrame frame{};
            frame.width = mv::kMvLogicalW;
            frame.height = mv::kMvLogicalH;
            frame.clear_color = pal.black_pure;
            frame.surfaces.insert_or_assign(
                77u, mv::MvSurfaceView{77u, 1u, p01c.width, p01c.height, p01c.rgba.data()});
            frame.surfaces.insert_or_assign(
                78u, mv::MvSurfaceView{78u, 1u, desert2.width, desert2.height, desert2.rgba.data()});
            frame.surfaces.insert_or_assign(
                79u, mv::MvSurfaceView{79u, 1u, fw.width, fw.height, fw.rgba.data()});
            frame.commands.push_back(
                make_rect_quad(77u, 0.0f, 0.0f, 745.0f, 400.0f, mv::MvSamplerMode::Linear));
            frame.commands.push_back(
                make_rect_quad(78u, 0.0f, 0.0f, 745.0f, 400.0f, mv::MvSamplerMode::Linear));
            frame.commands.push_back(
                make_rect_quad(79u, 100.0f, 50.0f, 192.0f, 192.0f, mv::MvSamplerMode::Linear));

            // Render across enough frames to finish adaptive chunked upload even under 4 MiB Applet staging
            const int frames_to_run = full_ram ? 5 : 24;
            for (int f_i = 0; f_i < frames_to_run; ++f_i) {
                const int cur_idx = (f_i % app::MvDeko3dRenderer::kCursorIconCount) + 1;
                const app::CursorRenderState cur{
                    true, cur_idx, 50.0f * static_cast<float>(cur_idx), 100.0f};
                TEST_CHECK(rhi.begin_frame(pal.black_pure));
                TEST_CHECK(renderer.render_frame(frame, cur));
                rhi.end_frame();
            }
            TEST_CHECK(renderer.stats().cursor_draws == static_cast<std::uint64_t>(frames_to_run));
            TEST_CHECK(rhi.pending_upload_count() == 0u);
            TEST_CHECK(rhi.max_upload_chunk_rows() > 0u);
            TEST_CHECK(rhi.max_upload_chunk_rows() <= rhi::Deko3dBackend::kMaxUploadChunkRows);
            TEST_CHECK(rhi.dynamic_vram_bytes() <= rhi.dynamic_vram_cap_bytes());
            TEST_CHECK(rhi.missing_texture_draw_count() == 0u);

            renderer.shutdown();
            rhi.wait_idle();
            TEST_CHECK(rhi.live_textures() == 0u);
            rhi.shutdown();
        }
    }

    // 6b. Real `.rpgmvo` assets across 22050/32000/44100/48000 Hz, mono & stereo, + LOOPSTART/LOOPLENGTH
    {
        auto bs = vfs.open_audio_stream("audio/bgm/Ariadne-Battle_loop", err);
        TEST_CHECK(bs != nullptr);
        auto st = audio::AudioStream::open_stream(std::move(bs), "audio/bgm/Ariadne-Battle_loop");
        TEST_CHECK(st != nullptr);
        TEST_CHECK(st->sample_rate() == 44100 && st->channels() == 2);
        TEST_CHECK(st->loop_start_frame() > 0 && st->loop_end_frame() > st->loop_start_frame());

        // Seek near loop_end_frame and decode across seam via AudrenMixer::decode_frames_with_loop
        const std::int64_t near_end = std::max<std::int64_t>(0, st->loop_end_frame() - 256);
        TEST_CHECK(st->seek_frame(near_end));
        std::vector<std::int16_t> pcm(1024u * 2u, 0);
        int loops_done = 0;
        bool eof = false;
        const std::size_t got = audio::AudrenMixer::decode_frames_with_loop(
            *st, pcm.data(), 1024u, /*loop_count=*/-1, loops_done, 0, 0, eof);
        TEST_CHECK(got == 1024u);
        TEST_CHECK(!eof);
        TEST_CHECK(loops_done >= 1);

        // Stream all 4 sample rates + mono/stereo simultaneously via MvAudrenSink on Core 2
        audio::AudrenMixer mixer;
        TEST_CHECK(mixer.init());
        app::MvAudrenSink sink;
        TEST_CHECK(sink.init(mixer, vfs));

        const mv::AudioHandle h_bgm44s = sink.create_voice("audio/bgm/Ariadne-Battle_loop.ogg"); // 44100 stereo + LOOPSTART
        const mv::AudioHandle h_bgm48s = sink.create_voice("audio/bgm/EveningCicada");           // 48000 stereo
        const mv::AudioHandle h_bgs44s = sink.create_voice("audio/bgs/City");                    // 44100 stereo BGS
        const mv::AudioHandle h_me48m  = sink.create_voice("audio/me/Akari_What");               // 48000 mono ME
        const mv::AudioHandle h_se32m  = sink.create_voice("audio/se/Switch3");                  // 32000 mono SE
        const mv::AudioHandle h_se22m  = sink.create_voice("audio/se/Absorb1");                  // 22050 mono SE

        // Test 48000 stereo BGM first, then switch to 44100 stereo loop BGM alongside BGS/ME/SE
        sink.play(h_bgm48s, true, 0.0, 0.85f, 1.0f, 0.0f);
        mixer.flush_pending_for_test();
        TEST_CHECK(sink.stream_open_failures() == 0u);
        TEST_CHECK(sink.is_playing(h_bgm48s));

        sink.play(h_bgm44s, true, 0.5, 0.90f, 1.15f, 0.0f);
        sink.play(h_bgs44s, true, 0.0, 0.75f, 1.0f, 0.0f);
        sink.play(h_me48m, false, 0.0, 0.80f, 1.0f, 0.0f);
        sink.play(h_se32m, false, 0.0, 0.70f, 1.0f, 0.0f);
        sink.play(h_se22m, false, 0.0, 0.60f, 1.0f, 0.0f);
        mixer.flush_pending_for_test();

        TEST_CHECK(sink.stream_open_failures() == 0u);
        TEST_CHECK(!sink.is_playing(h_bgm48s)); // Detach previous HW Voice 0 owner cleanly
        TEST_CHECK(sink.is_playing(h_bgm44s));
        TEST_CHECK(sink.is_playing(h_bgs44s));
        TEST_CHECK(sink.is_playing(h_me48m));
        TEST_CHECK(sink.is_playing(h_se32m));
        TEST_CHECK(sink.is_playing(h_se22m));
        TEST_CHECK(std::fabs(mixer.bgm_effective_volume() - 0.90f) < 0.01f);
        TEST_CHECK(std::fabs(mixer.bgm_pitch() - 1.15f) < 0.01f);

        // Also test 44100 mono BGM
        const mv::AudioHandle h_bgm44m = sink.create_voice("audio/bgm/InsectCicada");
        sink.play(h_bgm44m, true, 0.0, 1.0f, 1.0f, 0.0f);
        mixer.flush_pending_for_test();
        TEST_CHECK(sink.stream_open_failures() == 0u);
        TEST_CHECK(sink.is_playing(h_bgm44m));

        sink.shutdown();
        mixer.shutdown();
    }
}

// 8. Deko3dBackend two-tier Small/Large GPU image slab sub-allocator, Applet committed-slab cap,
//    zero-copy direct in-frame create_texture, and single-barrier-per-frame upload coalescing.
void test_deko3d_slab_direct_create_and_coalesced_barriers() {
    rhi::Deko3dBackend rhi;
    std::string err;
    TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/true, err));
    TEST_CHECK(rhi.image_slab_count() == 0u);
    TEST_CHECK(rhi.small_image_slab_count() == 0u);
    TEST_CHECK(rhi.large_image_slab_count() == 0u);
    TEST_CHECK(rhi.committed_slab_bytes() == 0u);
    TEST_CHECK(rhi.committed_slab_cap_bytes() == rhi::Deko3dBackend::kFullCommittedSlabCapBytes);
    TEST_CHECK(rhi.image_slab_allocations() == 0u);
    TEST_CHECK(rhi.small_slab_allocations() == 0u);
    TEST_CHECK(rhi.large_slab_allocations() == 0u);
    TEST_CHECK(rhi.direct_create_uploads() == 0u);
    TEST_CHECK(rhi.coalesced_upload_barriers() == 0u);

    const ui::ThemePalette pal = ui::ThemePalette::dark();
    std::vector<std::uint8_t> tile_px(256u * 256u * 4u, 0xABu); // 256 KiB each (Small tier boundary)

    // 8a. Multiple Small-tier sub-allocations (<= 256 KiB) pack into ONE 8 MiB Small slab;
    //     4 direct creates + 16 direct subrect uploads inside ONE frame coalesce into 1 GPU barrier!
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    std::vector<rhi::TextureHandle> handles;
    for (int i = 0; i < 4; ++i) {
        const rhi::TextureHandle h = rhi.create_texture(
            256, 256, rhi::TextureFormat::RGBA8, tile_px.data(),
            /*dynamic_lru=*/true, /*allow_direct_upload=*/true);
        TEST_CHECK(h != 0u);
        TEST_CHECK(rhi.is_texture_gpu_ready(h));
        handles.push_back(h);
    }
    TEST_CHECK(rhi.direct_create_uploads() == 4u);
    TEST_CHECK(rhi.pending_upload_count() == 0u);
    TEST_CHECK(rhi.image_slab_count() == 1u);
    TEST_CHECK(rhi.small_image_slab_count() == 1u);
    TEST_CHECK(rhi.large_image_slab_count() == 0u);
    TEST_CHECK(rhi.committed_slab_bytes() == rhi::Deko3dBackend::kFullSmallImageSlabBytes);
    TEST_CHECK(rhi.image_slab_allocations() == 4u);
    TEST_CHECK(rhi.small_slab_allocations() == 4u);
    TEST_CHECK(rhi.large_slab_allocations() == 0u);

    for (int i = 0; i < 16; ++i) {
        rhi.update_texture_subrect_strided(
            handles[static_cast<std::size_t>(i % 4)], (i % 4) * 16, (i / 4) * 16, 16, 16,
            tile_px.data(), 256u * 4u);
    }
    TEST_CHECK(rhi.direct_subrect_uploads() == 16u);
    TEST_CHECK(rhi.coalesced_upload_barriers() == 0u); // Deferred until end_frame()
    rhi.end_frame();
    TEST_CHECK(rhi.coalesced_upload_barriers() == 1u); // 20 uploads -> exactly 1 GPU barrier!

    // 8b. Idle frame with zero uploads emits 0 upload barriers.
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    rhi.end_frame();
    TEST_CHECK(rhi.coalesced_upload_barriers() == 1u);

    // 8c. Two-tier isolation & sorted range coalescing in BOTH Small and Large tiers:
    //     Destroy the 4x 256 KiB Small handles -> Small slab stays warm; re-allocating a Small
    //     256 KiB texture reuses Small Slab 0, while 1 MiB textures route to Large Slab (32 MiB).
    for (rhi::TextureHandle h : handles) rhi.destroy_texture(h);
    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);
    TEST_CHECK(rhi.small_image_slab_count() == 1u); // Warm Small slab retained

    std::vector<std::uint8_t> one_mib(512u * 512u * 4u, 0xCDu);
    std::vector<std::uint8_t> two_mib(1024u * 512u * 4u, 0xEFu);
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    const rhi::TextureHandle reused_small = rhi.create_texture(
        256, 256, rhi::TextureFormat::RGBA8, tile_px.data(),
        /*dynamic_lru=*/false, /*allow_direct_upload=*/true);
    TEST_CHECK(reused_small != 0u);
    TEST_CHECK(rhi.small_image_slab_count() == 1u);
    TEST_CHECK(rhi.small_slab_allocations() == 5u);

    const rhi::TextureHandle l1 = rhi.create_texture(
        512, 512, rhi::TextureFormat::RGBA8, one_mib.data(),
        /*dynamic_lru=*/true, /*allow_direct_upload=*/true);
    const rhi::TextureHandle l2 = rhi.create_texture(
        512, 512, rhi::TextureFormat::RGBA8, one_mib.data(),
        /*dynamic_lru=*/true, /*allow_direct_upload=*/true);
    TEST_CHECK(l1 != 0u && l2 != 0u);
    TEST_CHECK(rhi.large_image_slab_count() == 1u);
    TEST_CHECK(rhi.large_slab_allocations() == 2u);
    TEST_CHECK(rhi.image_slab_count() == 2u);
    TEST_CHECK(rhi.committed_slab_bytes() ==
               rhi::Deko3dBackend::kFullSmallImageSlabBytes +
                   rhi::Deko3dBackend::kFullLargeImageSlabBytes);
    rhi.end_frame();

    // Free l1 & l2, coalesce contiguous range inside Large Slab, then allocate 2 MiB into SAME slab.
    rhi.destroy_texture(l1);
    rhi.destroy_texture(l2);
    rhi.wait_idle();
    TEST_CHECK(rhi.large_image_slab_count() == 1u); // Warm Large slab retained

    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    const rhi::TextureHandle big_in_slab = rhi.create_texture(
        1024, 512, rhi::TextureFormat::RGBA8, two_mib.data(),
        /*dynamic_lru=*/true, /*allow_direct_upload=*/true);
    TEST_CHECK(big_in_slab != 0u);
    TEST_CHECK(rhi.large_image_slab_count() == 1u); // Reused coalesced Large slab
    TEST_CHECK(rhi.large_slab_allocations() == 3u);
    TEST_CHECK(rhi.image_slab_allocations() == 8u);

    // 8d. Oversized texture (> large_slab_size / 2 = 16 MiB) falls back cleanly to dedicated
    //     allocation without increasing image_slab_allocations_ or committed_slab_bytes_.
    const std::size_t committed_before_oversized = rhi.committed_slab_bytes();
    const rhi::TextureHandle oversized = rhi.create_texture(
        2493, 2600, rhi::TextureFormat::RGBA8, nullptr,
        /*dynamic_lru=*/true, /*allow_direct_upload=*/false);
    TEST_CHECK(oversized != 0u);
    TEST_CHECK(rhi.image_slab_allocations() == 8u);
    TEST_CHECK(rhi.committed_slab_bytes() == committed_before_oversized);
    rhi.end_frame();

    rhi.destroy_texture(reused_small);
    rhi.destroy_texture(big_in_slab);
    rhi.destroy_texture(oversized);
    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);
    rhi.shutdown();
    TEST_CHECK(rhi.image_slab_count() == 0u);
    TEST_CHECK(rhi.committed_slab_bytes() == 0u);

    // 8e. Applet mode: persistent tiny UI textures (Small 4 MiB slab) never pin Large (16 MiB) slabs,
    //     and total committed slab memory NEVER exceeds kAppletCommittedSlabCapBytes (64 MiB).
    TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/false, err));
    TEST_CHECK(rhi.image_slab_count() == 0u);
    TEST_CHECK(rhi.small_image_slab_count() == 0u);
    TEST_CHECK(rhi.large_image_slab_count() == 0u);
    TEST_CHECK(rhi.committed_slab_bytes() == 0u);
    TEST_CHECK(rhi.committed_slab_cap_bytes() == rhi::Deko3dBackend::kAppletCommittedSlabCapBytes);
    TEST_CHECK(rhi.image_slab_allocations() == 0u);
    TEST_CHECK(rhi.direct_create_uploads() == 0u);
    TEST_CHECK(rhi.coalesced_upload_barriers() == 0u);

    // Interleave 16 persistent 16 KiB UI icons with transient 6 MiB large textures (> 64 MiB total).
    std::vector<rhi::TextureHandle> persistent_ui;
    std::vector<rhi::TextureHandle> transient_large;
    for (int i = 0; i < 16; ++i) {
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        const rhi::TextureHandle ui_h = rhi.create_texture(
            64, 64, rhi::TextureFormat::RGBA8, nullptr, /*dynamic_lru=*/false);
        TEST_CHECK(ui_h != 0u);
        persistent_ui.push_back(ui_h);

        // 1536x1024 RGBA8 = 6 MiB (> 256 KiB Small threshold, <= 8 MiB Applet Large half-slab)
        const rhi::TextureHandle lg_h = rhi.create_texture(
            1536, 1024, rhi::TextureFormat::RGBA8, nullptr, /*dynamic_lru=*/true);
        TEST_CHECK(lg_h != 0u);
        transient_large.push_back(lg_h);
        rhi.end_frame();

        TEST_CHECK(rhi.small_image_slab_count() == 1u);
        TEST_CHECK(rhi.committed_slab_bytes() <= rhi::Deko3dBackend::kAppletCommittedSlabCapBytes);
        TEST_CHECK(rhi.dynamic_vram_bytes() <= rhi::Deko3dBackend::kAppletDynamicVramCapBytes);
    }

    // Destroy all remaining transient large textures: Large slabs become 100% empty and reclaim
    // cleanly without being pinned by the 16 persistent tiny UI icons!
    for (rhi::TextureHandle lg_h : transient_large) {
        if (rhi.is_texture_alive(lg_h)) rhi.destroy_texture(lg_h);
    }
    rhi.wait_idle();
    TEST_CHECK(rhi.small_image_slab_count() == 1u);
    TEST_CHECK(rhi.committed_slab_bytes() <=
               rhi::Deko3dBackend::kAppletSmallImageSlabBytes +
                   rhi::Deko3dBackend::kAppletLargeImageSlabBytes);
    for (rhi::TextureHandle ui_h : persistent_ui) {
        TEST_CHECK(rhi.is_texture_alive(ui_h));
        rhi.destroy_texture(ui_h);
    }
    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);
    rhi.shutdown();
    TEST_CHECK(rhi.image_slab_count() == 0u);
    TEST_CHECK(rhi.committed_slab_bytes() == 0u);
}

// 9. Deko3dBackend same-frame descriptor burst resilience (#68 P1-2):
//    - Pre-evicts LRU headroom at begin_frame() BEFORE in_frame_ = true
//    - Drains signaled retired fences and safe unreferenced deferred/LRU entries under burst pressure
//      instead of returning 0u (dropped sprites)
//    - Preserves in-frame drawn textures, h <= 8 OneGob, and live_textures() == 0 on shutdown.
void test_deko3d_descriptor_headroom_and_burst_recovery() {
    const ui::ThemePalette pal = ui::ThemePalette::dark();
    std::string err;

    // 9a. Full-RAM default headroom == kDescriptorFrameHeadroom (128).
    {
        rhi::Deko3dBackend rhi;
        TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/true, err));
        TEST_CHECK(rhi.descriptor_frame_headroom() == rhi::Deko3dBackend::kDescriptorFrameHeadroom);
        TEST_CHECK(rhi.descriptor_frame_headroom() == 128u);
        rhi.shutdown();
    }

    // 9b. Pre-eviction at begin_frame() restores burst headroom before in_frame_ = true.
    {
        rhi::Deko3dBackend rhi;
        TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/true, err));
        rhi.set_host_descriptor_limit_for_test(64u);
        TEST_CHECK(rhi.descriptor_frame_headroom() == 32u);

        // Frame 1: fill 50 descriptors (leaving 14 < 32 headroom).
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        for (int i = 0; i < 50; ++i) {
            const rhi::TextureHandle h = rhi.create_texture(
                64, 64, rhi::TextureFormat::RGBA8, nullptr, /*dynamic_lru=*/true);
            TEST_CHECK(h != 0u);
        }
        rhi.end_frame();
        TEST_CHECK(rhi.free_descriptor_count() < 32u);

        // Frame 2: begin_frame() pre-evicts BEFORE in_frame_ = true so a full 32-texture burst fits!
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(rhi.free_descriptor_count() >= 32u);
        TEST_CHECK(rhi.total_lru_evictions() > 0u);
        for (int i = 0; i < 32; ++i) {
            const rhi::TextureHandle h = rhi.create_texture(
                64, 64, rhi::TextureFormat::RGBA8, nullptr, /*dynamic_lru=*/true);
            TEST_CHECK(h != 0u);
        }
        rhi.end_frame();

        rhi.shutdown();
        TEST_CHECK(rhi.live_textures() == 0u);
        TEST_CHECK(rhi.retired_textures() == 0u);
    }

    // 9c. Extreme same-frame burst exceeding BOTH kDescriptorPressureThreshold (16) AND pre-evicted
    //     headroom while in_frame_ == true: drains signaled fences & unreferenced stale textures
    //     without returning 0u, while keeping active-frame drawn textures intact.
    {
        rhi::Deko3dBackend rhi;
        TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/true, err));
        rhi.set_host_descriptor_limit_for_test(48u); // headroom == 24

        std::vector<std::uint8_t> px64(64u * 64u * 4u, 0xCCu);
        std::vector<std::uint8_t> bar_px(64u * 6u * 4u, 0xFFu);

        // Frame 1: create 40 textures (leaving only 8 free) and retire 4 via mid-frame destroy.
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        std::vector<rhi::TextureHandle> frame1_handles;
        for (int i = 0; i < 40; ++i) {
            const rhi::TextureHandle h = rhi.create_texture(
                64, 64, rhi::TextureFormat::RGBA8, px64.data(),
                /*dynamic_lru=*/true, /*allow_direct_upload=*/true);
            TEST_CHECK(h != 0u);
            frame1_handles.push_back(h);
        }
        for (int i = 0; i < 4; ++i) {
            rhi.destroy_texture(frame1_handles[static_cast<std::size_t>(i)]);
        }
        rhi.end_frame();
        // Simulate GPU completing Frame 1's fence so non-blocking fence poll can reclaim it.
        rhi.signal_host_fences_for_test();

        // Frame 2: draw a narrow h<=8 OneGob texture + burst-create 36 NEW textures in ONE frame!
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        const rhi::TextureHandle hud_bar = rhi.create_texture(
            64, 6, rhi::TextureFormat::RGBA8, bar_px.data(),
            /*dynamic_lru=*/true, /*allow_direct_upload=*/true);
        TEST_CHECK(hud_bar != 0u);
        TEST_CHECK(rhi.uses_one_gob_tile_fix(hud_bar));
        rhi.draw_quad(rhi::RectF{0.0f, 0.0f, 64.0f, 6.0f}, rhi::RectF{0.0f, 0.0f, 1.0f, 1.0f},
                      hud_bar, pal.white_pure, false, rhi::SamplerFilter::Nearest);

        std::vector<rhi::TextureHandle> burst;
        for (int i = 0; i < 36; ++i) {
            const rhi::TextureHandle h = rhi.create_texture(
                64, 64, rhi::TextureFormat::RGBA8, px64.data(),
                /*dynamic_lru=*/true, /*allow_direct_upload=*/true);
            TEST_CHECK(h != 0u); // Never drops sprites mid-frame!
            rhi.draw_quad(rhi::RectF{0.0f, 0.0f, 32.0f, 32.0f}, rhi::RectF{0.0f, 0.0f, 1.0f, 1.0f},
                          h, pal.white_pure, false, rhi::SamplerFilter::Linear);
            burst.push_back(h);
        }
        TEST_CHECK(rhi.is_texture_alive(hud_bar));
        for (rhi::TextureHandle h : burst) {
            TEST_CHECK(rhi.is_texture_alive(h));
        }
        rhi.end_frame();
        TEST_CHECK(rhi.missing_texture_draw_count() == 0u);

        rhi.shutdown();
        TEST_CHECK(rhi.live_textures() == 0u);
        TEST_CHECK(rhi.retired_textures() == 0u);
        TEST_CHECK(rhi.image_slab_count() == 0u);
    }
}

// 10. Wave 11 A5 + B13d prep:
//     - MvDeko3dRenderer::on_display_mode_changed() drops display-dependent layer_rts_ and resets
//       frames_rendered=0 (so stale 720p scene_cur_ is never held at 1080p) WITHOUT destroying
//       live VRAM surfaces_ (0 texture re-uploads on dock/undock!).
//     - MvDeko3dRenderer::stats().skipped_unready_texture_draws tracks !gpu_ready skips accurately,
//       remains 0 for Frame-0 multi-chunk direct uploads (firework 960x2688), increments for truly
//       oversized deferred textures (Parallax_01c 2493x2600), and stays monotonic across mode switch.
void test_mv_deko3d_renderer_display_mode_switch_and_unready_stats() {
    const ui::ThemePalette pal = ui::ThemePalette::dark();
    const app::CursorRenderState no_cursor{};
    std::string err;

    rhi::Deko3dBackend rhi;
    TEST_CHECK(rhi.init("romfs/shaders", 1280, 720, /*full_ram_mode=*/true, err));
    app::MvDeko3dRenderer renderer;
    TEST_CHECK(renderer.init(rhi, pal));
    TEST_CHECK(renderer.stats().skipped_unready_texture_draws == 0u);

    std::vector<std::uint8_t> pix_a(128u * 128u * 4u, 0xAAu);
    std::vector<std::uint8_t> pix_b(256u * 128u * 4u, 0xBBu);
    mv::MvRenderFrame frame{};
    frame.width = mv::kMvLogicalW;
    frame.height = mv::kMvLogicalH;
    frame.clear_color = pal.black_pure;
    frame.surfaces.insert_or_assign(101u, mv::MvSurfaceView{101u, 1u, 128, 128, pix_a.data()});
    frame.surfaces.insert_or_assign(102u, mv::MvSurfaceView{102u, 1u, 256, 128, pix_b.data()});

    mv::MvDrawCmd push{};
    push.kind = mv::MvDrawCmdKind::PushLayer;
    mv::MvDrawCmd pop{};
    pop.kind = mv::MvDrawCmdKind::PopLayer;
    pop.shader = mv::MvShaderKind::Quad;
    pop.blend = mv::MvBlendMode::Normal;

    frame.commands.push_back(make_rect_quad(101u, 0.0f, 0.0f, 128.0f, 128.0f, mv::MvSamplerMode::Linear));
    frame.commands.push_back(push);
    frame.commands.push_back(make_rect_quad(102u, 10.0f, 10.0f, 256.0f, 128.0f, mv::MvSamplerMode::Linear));
    frame.commands.push_back(pop);

    // Render 2 frames at 720p handheld so surfaces_ (2) and layer_rts_ (1) are populated.
    for (int i = 0; i < 2; ++i) {
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(frame, no_cursor));
        rhi.end_frame();
    }
    TEST_CHECK(renderer.stats().frames_rendered == 2u);
    TEST_CHECK(renderer.cached_surface_count() == 2u);
    TEST_CHECK(renderer.layer_rt_pool_size() == 1u);
    TEST_CHECK(rhi.live_textures() == 3u); // 2 surfaces + 1 layer RT
    const std::uint64_t uploads_before_dock = renderer.stats().texture_uploads;
    const std::uint64_t reuses_before_dock = renderer.stats().texture_reuses;

    // Dock switch 720p -> 1080p: ONLY layer_rts_ cleared, frames_rendered reset to 0, surfaces_ preserved!
    rhi.set_display_crop(1920, 1080);
    renderer.on_display_mode_changed();
    TEST_CHECK(renderer.layer_rt_pool_size() == 0u);
    TEST_CHECK(renderer.cached_surface_count() == 2u);
    TEST_CHECK(renderer.stats().frames_rendered == 0u);
    TEST_CHECK(rhi.live_textures() == 2u); // Only the 2 VRAM surfaces remain live!

    // A hold_previous_frame right after dock switch MUST NOT hold stale 720p scene_cur_!
    {
        mv::MvRenderFrame held{};
        held.width = mv::kMvLogicalW;
        held.height = mv::kMvLogicalH;
        held.clear_color = pal.black_pure;
        held.hold_previous_frame = true;
        const std::uint64_t held_before = renderer.stats().held_frames;
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(held, no_cursor));
        rhi.end_frame();
        TEST_CHECK(renderer.stats().held_frames == held_before);
        TEST_CHECK(renderer.stats().frames_rendered == 1u);
        TEST_CHECK(rhi.scene_physical_width() == 1920u && rhi.scene_physical_height() == 1032u);
    }

    // Next normal frame at 1080p reuses BOTH VRAM surfaces with ZERO re-uploads and creates new 1080p layer RT!
    TEST_CHECK(rhi.begin_frame(pal.black_pure));
    TEST_CHECK(renderer.render_frame(frame, no_cursor));
    rhi.end_frame();
    TEST_CHECK(renderer.stats().texture_uploads == uploads_before_dock);
    TEST_CHECK(renderer.stats().texture_reuses == reuses_before_dock + 2u);
    TEST_CHECK(renderer.layer_rt_pool_size() == 1u);
    TEST_CHECK(rhi.live_textures() == 3u);
    TEST_CHECK(rhi.missing_texture_draw_count() == 0u);

    // A3 + B13d: Frame-0 firework (960x2688 = 9.84 MiB) uploads directly with 0 unready skips,
    //            while oversized Parallax_01c (2493x2600 = 24.73 MiB > 22 MiB usable) defers and
    //            increments renderer.stats().skipped_unready_texture_draws!
    {
        std::vector<std::uint8_t> fw_px(960u * 2688u * 4u, 0x66u);
        mv::MvRenderFrame fw_frame{};
        fw_frame.width = mv::kMvLogicalW;
        fw_frame.height = mv::kMvLogicalH;
        fw_frame.clear_color = pal.black_pure;
        fw_frame.surfaces.insert_or_assign(201u, mv::MvSurfaceView{201u, 1u, 960, 2688, fw_px.data()});
        fw_frame.commands.push_back(
            make_rect_quad(201u, 0.0f, 0.0f, 192.0f, 192.0f, mv::MvSamplerMode::Linear));
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(fw_frame, no_cursor));
        rhi.end_frame();
        TEST_CHECK(rhi.pending_upload_count() == 0u);
        TEST_CHECK(renderer.stats().skipped_unready_texture_draws == 0u);

        std::vector<std::uint8_t> big_px(2493u * 2600u * 4u, 0x44u);
        mv::MvRenderFrame big_frame{};
        big_frame.width = mv::kMvLogicalW;
        big_frame.height = mv::kMvLogicalH;
        big_frame.clear_color = pal.black_pure;
        big_frame.surfaces.insert_or_assign(202u, mv::MvSurfaceView{202u, 1u, 2493, 2600, big_px.data()});
        big_frame.commands.push_back(
            make_rect_quad(202u, 0.0f, 0.0f, 745.0f, 400.0f, mv::MvSamplerMode::Linear));
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(big_frame, no_cursor));
        rhi.end_frame();
        TEST_CHECK(renderer.stats().skipped_unready_texture_draws >= 1u);
        TEST_CHECK(renderer.stats().skipped_unready_texture_draws == rhi.skipped_unready_texture_draws());

        // Drain deferred upload until gpu_ready, then confirm skipped counter stops growing.
        for (int i = 0; i < 6 && rhi.pending_upload_count() > 0u; ++i) {
            TEST_CHECK(rhi.begin_frame(pal.black_pure));
            TEST_CHECK(renderer.render_frame(big_frame, no_cursor));
            rhi.end_frame();
        }
        TEST_CHECK(rhi.pending_upload_count() == 0u);
        const std::uint64_t settled_skips = renderer.stats().skipped_unready_texture_draws;
        TEST_CHECK(rhi.begin_frame(pal.black_pure));
        TEST_CHECK(renderer.render_frame(big_frame, no_cursor));
        rhi.end_frame();
        TEST_CHECK(renderer.stats().skipped_unready_texture_draws == settled_skips);

        // Counter stays monotonic across another display mode switch and after shutdown().
        rhi.set_display_crop(1280, 720);
        renderer.on_display_mode_changed();
        TEST_CHECK(renderer.stats().skipped_unready_texture_draws == settled_skips);
        renderer.shutdown();
        TEST_CHECK(renderer.stats().skipped_unready_texture_draws == settled_skips);
    }

    rhi.wait_idle();
    TEST_CHECK(rhi.live_textures() == 0u);
    rhi.shutdown();
}

// 11. Wave 11 B9: MvSaveStore read-through cache, .bak recovery on cold read, byte-identical
//     unchanged-write skip, 4 -> 1 single-frame deferred commit coalescing, and bounded LRU cap.
void test_mv_save_store_b9_cache_skip_and_deferred_commit() {
    namespace fs = std::filesystem;
    const fs::path tmp_root =
        fs::temp_directory_path() / ("winter_test_save_b9_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root / "save", ec);
    const std::string save_dir = (tmp_root / "save").string();

    // 11a. Default mode (deferred_commit == false): RPG Maker MV 4-step slot overwrite fires 4 commits
    {
        mv::MvSaveStore store(save_dir);
        TEST_CHECK(!store.deferred_commit());
        TEST_CHECK(!store.has_pending_commit());
        std::string err;
        TEST_CHECK(store.save_item("RPG File1", "SLOT1_V1", err));
        TEST_CHECK(store.commit_count() == 1u);

        // Simulate RPG Maker MV overwrite sequence: File1bak -> File1 -> Global -> remove File1bak
        TEST_CHECK(store.save_item("RPG File1bak", "SLOT1_V1", err));
        TEST_CHECK(store.save_item("RPG File1", "SLOT1_V2", err));
        TEST_CHECK(store.save_item("RPG Global", "GLOBAL_V2", err));
        TEST_CHECK(store.remove_item("RPG File1bak"));
        TEST_CHECK(store.commit_count() == 5u); // 1 initial + 4 immediate commits
    }

    // 11b. Cold store read-through cache (sai_Scenefile 17+ reads -> 1 disk read + 16+ cache hits)
    //      plus key-alias coherence and unchanged-write skip on cold & warm cache.
    {
        mv::MvSaveStore store(save_dir);
        std::string out, err;
        TEST_CHECK(store.disk_read_count() == 0u && store.cache_hit_count() == 0u);

        // Cold read hits disk once, then 20 repeated loads/has_item checks hit RAM cache!
        TEST_CHECK(store.load_item("RPG Global", out) && out == "GLOBAL_V2");
        TEST_CHECK(store.disk_read_count() == 1u && store.cache_hit_count() == 0u);
        for (int i = 0; i < 20; ++i) {
            TEST_CHECK(store.load_item("RPG Global", out) && out == "GLOBAL_V2");
            TEST_CHECK(store.has_item("global.rpgsave"));
        }
        TEST_CHECK(store.disk_read_count() == 1u);
        TEST_CHECK(store.cache_hit_count() == 40u);

        // Negative cache for empty slots 2..16 avoids repeated NAND lookups on cursor move.
        for (int pass = 0; pass < 3; ++pass) {
            for (int slot = 2; slot <= 16; ++slot) {
                TEST_CHECK(!store.has_item("RPG File" + std::to_string(slot)));
            }
        }
        TEST_CHECK(store.cache_hit_count() >= 40u + 30u); // 2nd & 3rd passes all cache hits

        // Byte-identical save on warm cache skips atomic write AND commit!
        const std::size_t writes_before = store.write_count();
        const std::size_t commits_before = store.commit_count();
        TEST_CHECK(store.save_item("RPG Global", "GLOBAL_V2", err));
        TEST_CHECK(store.write_count() == writes_before);
        TEST_CHECK(store.commit_count() == commits_before);
        TEST_CHECK(store.unchanged_skip_count() == 1u);

        // Byte-identical save on COLD key ("RPG File1" not yet loaded by this store) ALSO skips!
        TEST_CHECK(store.save_item("RPG File1", "SLOT1_V2", err));
        TEST_CHECK(store.write_count() == writes_before);
        TEST_CHECK(store.commit_count() == commits_before);
        TEST_CHECK(store.unchanged_skip_count() == 2u);

        // Key-alias coherence: update via "RPG File1", read via "file1.rpgsave" -> hits cache!
        TEST_CHECK(store.save_item("RPG File1", "SLOT1_V3", err));
        TEST_CHECK(store.write_count() == writes_before + 1u);
        const std::size_t disk_reads_before_alias = store.disk_read_count();
        TEST_CHECK(store.load_item("file1.rpgsave", out) && out == "SLOT1_V3");
        TEST_CHECK(store.disk_read_count() == disk_reads_before_alias);

        // clear_cache() forces next load_item back to disk.
        store.clear_cache();
        TEST_CHECK(store.cache_entry_count() == 0u && store.cache_bytes() == 0u);
        TEST_CHECK(store.load_item("RPG File1", out) && out == "SLOT1_V3");
        TEST_CHECK(store.disk_read_count() == disk_reads_before_alias + 1u);
    }

    // 11c. Cold disk `.bak` self-healing preserved with cache populated after recovery
    {
        const fs::path f4 = tmp_root / "save" / "file4.rpgsave";
        const fs::path f4_bak = tmp_root / "save" / "file4.rpgsave.bak";
        {
            std::ofstream ofs(f4, std::ios::binary | std::ios::trunc);
            const char zeros[12]{};
            ofs.write(zeros, sizeof(zeros)); // corrupt primary
        }
        {
            std::ofstream ofs(f4_bak, std::ios::binary | std::ios::trunc);
            ofs << "RECOVERED_SLOT4";
        }

        mv::MvSaveStore store(save_dir);
        std::string out;
        TEST_CHECK(store.load_item("RPG File4", out) && out == "RECOVERED_SLOT4");
        TEST_CHECK(store.recovery_count() == 1u);
        TEST_CHECK(store.disk_read_count() == 1u);
        TEST_CHECK(store.commit_count() == 1u);
        // Subsequent read hits cache with 0 extra disk reads.
        TEST_CHECK(store.load_item("RPG File4", out) && out == "RECOVERED_SLOT4");
        TEST_CHECK(store.disk_read_count() == 1u && store.cache_hit_count() == 1u);
    }

    // 11d. Single-frame deferred commit: 4-step slot overwrite coalesces 4 -> 1 commit, while
    //      4-step atomic writes still land on disk immediately!
    {
        mv::MvSaveStore store(save_dir);
        store.set_deferred_commit(true);
        TEST_CHECK(store.deferred_commit());
        TEST_CHECK(!store.has_pending_commit());
        TEST_CHECK(!store.flush_pending_commit()); // no-op when clean

        std::string err;
        TEST_CHECK(store.save_item("RPG File1bak", "SLOT1_V3", err));
        TEST_CHECK(store.save_item("RPG File1", "SLOT1_V4", err));
        TEST_CHECK(store.save_item("RPG Global", "GLOBAL_V4", err));
        TEST_CHECK(store.remove_item("RPG File1bak"));

        // 0 commits before flush, yet atomic writes already persisted on disk!
        TEST_CHECK(store.commit_count() == 0u);
        TEST_CHECK(store.has_pending_commit());
        {
            mv::MvSaveStore reader(save_dir);
            std::string disk_val;
            TEST_CHECK(reader.load_item("RPG File1", disk_val) && disk_val == "SLOT1_V4");
            TEST_CHECK(reader.load_item("RPG Global", disk_val) && disk_val == "GLOBAL_V4");
            TEST_CHECK(!reader.has_item("RPG File1bak"));
        }

        // Single end-of-frame flush commits ONCE (4 -> 1 coalescing!) and becomes idempotent.
        TEST_CHECK(store.flush_pending_commit());
        TEST_CHECK(store.commit_count() == 1u);
        TEST_CHECK(!store.has_pending_commit());
        TEST_CHECK(!store.flush_pending_commit());
        TEST_CHECK(store.commit_count() == 1u);

        // Disabling deferred_commit while dirty auto-flushes cleanly.
        TEST_CHECK(store.save_item("RPG Config", "CFG_V2", err));
        TEST_CHECK(store.has_pending_commit() && store.commit_count() == 1u);
        store.set_deferred_commit(false);
        TEST_CHECK(!store.has_pending_commit() && store.commit_count() == 2u);

        // Bounded cache cap (<= kMaxCacheEntries=32 & <= kMaxCacheBytes=8 MiB)
        store.set_deferred_commit(true);
        for (int i = 1; i <= 40; ++i) {
            TEST_CHECK(store.save_item("RPG File" + std::to_string(i),
                                       "PAYLOAD_" + std::to_string(i), err));
            TEST_CHECK(store.cache_entry_count() <= mv::MvSaveStore::kMaxCacheEntries);
            TEST_CHECK(store.cache_bytes() <= mv::MvSaveStore::kMaxCacheBytes);
        }
        // Destructor auto-flushes remaining pending commit cleanly on scope exit!
        TEST_CHECK(store.has_pending_commit());
    }

    fs::remove_all(tmp_root, ec);
}

// 12. Wave 11 B11b: MvAudrenSink + AudrenMixer Core-2 short-SE PCM16 LRU cache end-to-end
//     (canonical key dedup, concurrent playback with independent pitch/pan/volume, loop & >384 KiB
//     bypass, plus real clean_v104 .rpgmvo short-SE cache hit check when sample is present).
void test_mv_audren_sink_b11b_se_pcm16_cache() {
    namespace fs = std::filesystem;
    const fs::path tmp_root =
        fs::temp_directory_path() / ("winter_test_sink_b11b_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root / "data", ec);
    {
        std::ofstream ofs(tmp_root / "data" / "System.json");
        ofs << R"({"gameTitle":"WinterTestB11b","encryptionKey":""})";
    }

    vfs::RpgmvVfs vfs;
    std::string err;
    TEST_CHECK(vfs.mount(tmp_root.string(), err));
    vfs.set_memory_overlay("audio/se/Cursor1.ogg", make_wav_pcm16(22050, 1, 4410u));  // 8.8 KiB
    vfs.set_memory_overlay("audio/se/LongSe.ogg", make_wav_pcm16(44100, 2, 110250u)); // 441 KiB > 384 KiB

    audio::AudrenMixer mixer;
    TEST_CHECK(mixer.init());
    app::MvAudrenSink sink;
    TEST_CHECK(sink.init(mixer, vfs));

    // 12a. Canonical key dedup: "audio/se/Cursor1" and "audio/se/Cursor1.ogg" hit SAME Core-2 cache entry!
    const mv::AudioHandle h1 = sink.create_voice("audio/se/Cursor1");
    const mv::AudioHandle h2 = sink.create_voice("audio/se/Cursor1.ogg");
    const mv::AudioHandle h3 = sink.create_voice("audio/se/Cursor1");
    sink.play(h1, false, 0.0, 0.8f, 1.0f, -0.5f);
    mixer.flush_pending_for_test();
    TEST_CHECK(sink.se_cache_misses() == 1u && sink.se_cache_hits() == 0u);
    TEST_CHECK(sink.se_cache_entries() == 1u);

    sink.play(h2, false, 0.0, 0.6f, 1.2f, 0.5f);
    sink.play(h3, false, 0.0, 1.0f, 0.8f, 0.0f);
    mixer.flush_pending_for_test();
    TEST_CHECK(sink.stream_open_failures() == 0u);
    TEST_CHECK(sink.se_cache_misses() == 1u && sink.se_cache_hits() == 2u);
    TEST_CHECK(sink.is_playing(h1) && sink.is_playing(h2) && sink.is_playing(h3));

    // 12b. Looping SE & >384 KiB SE bypass cache cleanly
    const mv::AudioHandle h_loop = sink.create_voice("audio/se/Cursor1");
    const mv::AudioHandle h_big = sink.create_voice("audio/se/LongSe");
    sink.play(h_loop, /*loop=*/true, 0.0, 0.7f, 1.0f, 0.0f);
    sink.play(h_big, /*loop=*/false, 0.0, 0.9f, 1.0f, 0.0f);
    mixer.flush_pending_for_test();
    TEST_CHECK(sink.stream_open_failures() == 0u);
    TEST_CHECK(sink.se_cache_bypassed() >= 2u);
    TEST_CHECK(sink.se_cache_entries() == 1u); // Only Cursor1 cached!

    sink.shutdown();
    mixer.shutdown();
    fs::remove_all(tmp_root, ec);

    // 12c. Real clean_v104 encrypted `.rpgmvo` short SE cache hit verification
    const std::string sample_dir = find_clean_sample_dir();
    if (!sample_dir.empty()) {
        vfs::RpgmvVfs real_vfs;
        TEST_CHECK(real_vfs.mount(sample_dir, err));
        audio::AudrenMixer real_mixer;
        TEST_CHECK(real_mixer.init());
        app::MvAudrenSink real_sink;
        TEST_CHECK(real_sink.init(real_mixer, real_vfs));

        const mv::AudioHandle s1 = real_sink.create_voice("audio/se/Switch3");
        const mv::AudioHandle s2 = real_sink.create_voice("audio/se/Switch3.ogg");
        const mv::AudioHandle s3 = real_sink.create_voice("audio/se/Absorb1");
        const mv::AudioHandle s4 = real_sink.create_voice("audio/se/Absorb1");

        real_sink.play(s1, false, 0.0, 0.8f, 1.0f, -0.3f);
        real_sink.play(s3, false, 0.0, 0.7f, 1.0f, 0.3f);
        real_mixer.flush_pending_for_test();
        TEST_CHECK(real_sink.stream_open_failures() == 0u);
        TEST_CHECK(real_sink.se_cache_misses() == 2u && real_sink.se_cache_hits() == 0u);
        TEST_CHECK(real_sink.se_cache_entries() == 2u);

        // Concurrent replay bypasses XOR decrypt + ov_open_callbacks!
        real_sink.play(s2, false, 0.0, 0.9f, 1.1f, 0.2f);
        real_sink.play(s4, false, 0.0, 0.6f, 0.9f, -0.2f);
        real_mixer.flush_pending_for_test();
        TEST_CHECK(real_sink.stream_open_failures() == 0u);
        TEST_CHECK(real_sink.se_cache_misses() == 2u && real_sink.se_cache_hits() == 2u);
        TEST_CHECK(real_sink.is_playing(s1) && real_sink.is_playing(s2) &&
                   real_sink.is_playing(s3) && real_sink.is_playing(s4));

        real_sink.shutdown();
        real_mixer.shutdown();
    }
}

} // namespace

int main() {
    test_deko3d_phase3_extensions();
    test_mv_deko3d_renderer_samplers_and_tiling();
    test_mv_deko3d_renderer_dirty_rect_and_cursor_halo();
    test_mv_deko3d_renderer_layers_and_dock_resize();
    test_mv_deko3d_renderer_oversized_lru_and_prune();
    test_mv_audren_sink_synthetic();
    test_real_clean_sample_integration();
    test_deko3d_slab_direct_create_and_coalesced_barriers();
    test_deko3d_descriptor_headroom_and_burst_recovery();
    test_mv_deko3d_renderer_display_mode_switch_and_unready_stats();
    test_mv_save_store_b9_cache_skip_and_deferred_commit();
    test_mv_audren_sink_b11b_se_pcm16_cache();
    std::printf("[PASS] AppRhiAudioTests (12/12 suites green)\n");
    return 0;
}
