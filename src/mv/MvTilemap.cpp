#include "mv/MvTilemap.hpp"

#include <algorithm>
#include <cmath>

namespace winter::mv {

namespace {

// Exact RPG Maker MV 1.6.x autotile tables (4 quadrants per shape: [qsx, qsy] in half-tile units).
constexpr int kFloorAutotileTable[48][4][2] = {
    {{2,4},{1,4},{2,3},{1,3}}, {{2,0},{1,4},{2,3},{1,3}},
    {{2,4},{3,0},{2,3},{1,3}}, {{2,0},{3,0},{2,3},{1,3}},
    {{2,4},{1,4},{2,3},{3,1}}, {{2,0},{1,4},{2,3},{3,1}},
    {{2,4},{3,0},{2,3},{3,1}}, {{2,0},{3,0},{2,3},{3,1}},
    {{2,4},{1,4},{2,1},{1,3}}, {{2,0},{1,4},{2,1},{1,3}},
    {{2,4},{3,0},{2,1},{1,3}}, {{2,0},{3,0},{2,1},{1,3}},
    {{2,4},{1,4},{2,1},{3,1}}, {{2,0},{1,4},{2,1},{3,1}},
    {{2,4},{3,0},{2,1},{3,1}}, {{2,0},{3,0},{2,1},{3,1}},
    {{0,4},{1,4},{0,3},{1,3}}, {{0,4},{3,0},{0,3},{1,3}},
    {{0,4},{1,4},{0,3},{3,1}}, {{0,4},{3,0},{0,3},{3,1}},
    {{2,2},{1,2},{2,3},{1,3}}, {{2,2},{1,2},{2,3},{3,1}},
    {{2,2},{1,2},{2,1},{1,3}}, {{2,2},{1,2},{2,1},{3,1}},
    {{2,4},{3,4},{2,3},{3,3}}, {{2,4},{3,4},{2,1},{3,3}},
    {{2,0},{3,4},{2,3},{3,3}}, {{2,0},{3,4},{2,1},{3,3}},
    {{2,4},{1,4},{2,5},{1,5}}, {{2,0},{1,4},{2,5},{1,5}},
    {{2,4},{3,0},{2,5},{1,5}}, {{2,0},{3,0},{2,5},{1,5}},
    {{0,4},{3,4},{0,3},{3,3}}, {{2,2},{1,2},{2,5},{1,5}},
    {{0,2},{1,2},{0,3},{1,3}}, {{0,2},{1,2},{0,3},{3,1}},
    {{2,2},{3,2},{2,3},{3,3}}, {{2,2},{3,2},{2,1},{3,3}},
    {{2,4},{3,4},{2,5},{3,5}}, {{2,0},{3,4},{2,5},{3,5}},
    {{0,4},{1,4},{0,5},{1,5}}, {{0,4},{3,0},{0,5},{1,5}},
    {{0,2},{3,2},{0,3},{3,3}}, {{0,2},{1,2},{0,5},{1,5}},
    {{0,4},{3,4},{0,5},{3,5}}, {{2,2},{3,2},{2,5},{3,5}},
    {{0,2},{3,2},{0,5},{3,5}}, {{0,0},{1,0},{0,1},{1,1}},
};

constexpr int kWallAutotileTable[16][4][2] = {
    {{2,2},{1,2},{2,1},{1,1}}, {{0,2},{1,2},{0,1},{1,1}},
    {{2,0},{1,0},{2,1},{1,1}}, {{0,0},{1,0},{0,1},{1,1}},
    {{2,2},{3,2},{2,1},{3,1}}, {{0,2},{3,2},{0,1},{3,1}},
    {{2,0},{3,0},{2,1},{3,1}}, {{0,0},{3,0},{0,1},{3,1}},
    {{2,2},{1,2},{2,3},{1,3}}, {{0,2},{1,2},{0,3},{1,3}},
    {{2,0},{1,0},{2,3},{1,3}}, {{0,0},{1,0},{0,3},{1,3}},
    {{2,2},{3,2},{2,3},{3,3}}, {{0,2},{3,2},{0,3},{3,3}},
    {{2,0},{3,0},{2,3},{3,3}}, {{0,0},{3,0},{0,3},{3,3}},
};

constexpr int kWaterfallAutotileTable[4][4][2] = {
    {{2,0},{1,0},{2,1},{1,1}}, {{0,0},{1,0},{0,1},{1,1}},
    {{2,0},{3,0},{2,1},{3,1}}, {{0,0},{3,0},{0,1},{3,1}},
};

inline int pos_mod(int a, int n) noexcept {
    if (n <= 0) return 0;
    const int r = a % n;
    return (r < 0) ? (r + n) : r;
}

inline int read_map_data(const MvTilemap::Params& p, int x, int y, int z) noexcept {
    if (p.map_width <= 0 || p.map_height <= 0 || p.map_data.empty()) return 0;
    if (p.horizontal_wrap) x = pos_mod(x, p.map_width);
    if (p.vertical_wrap) y = pos_mod(y, p.map_height);
    if (x < 0 || x >= p.map_width || y < 0 || y >= p.map_height) return 0;
    const std::size_t idx =
        (static_cast<std::size_t>(z) * static_cast<std::size_t>(p.map_height) +
         static_cast<std::size_t>(y)) *
            static_cast<std::size_t>(p.map_width) +
        static_cast<std::size_t>(x);
    return (idx < p.map_data.size()) ? p.map_data[idx] : 0;
}

inline int tile_flag(const MvTilemap::Params& p, int tile_id) noexcept {
    if (tile_id < 0 || static_cast<std::size_t>(tile_id) >= p.flags.size()) return 0;
    return p.flags[static_cast<std::size_t>(tile_id)];
}

inline bool is_higher_tile(const MvTilemap::Params& p, int tile_id) noexcept {
    return (tile_flag(p, tile_id) & 0x10) != 0;
}

inline bool is_table_tile(const MvTilemap::Params& p, int tile_id) noexcept {
    return MvTilemap::is_tile_a2(tile_id) && ((tile_flag(p, tile_id) & 0x80) != 0);
}

void push_quad(const MvTilemap::Params& p, int set_number, float sx, float sy, float sw, float sh,
               float dx, float dy, float dw, float dh, std::vector<MvDrawCmd>& out) {
    if (set_number < 0 || static_cast<std::size_t>(set_number) >= MvTilemap::kTilesetSlotCount) {
        return;
    }
    const auto& ts = p.tilesets[static_cast<std::size_t>(set_number)];
    if (ts.surface == 0u || ts.width <= 0 || ts.height <= 0 || sw <= 0.0f || sh <= 0.0f) return;

    const float inv_w = 1.0f / static_cast<float>(ts.width);
    const float inv_h = 1.0f / static_cast<float>(ts.height);
    const float raw_u0 = sx * inv_w;
    const float raw_v0 = sy * inv_h;
    const float raw_u1 = (sx + sw) * inv_w;
    const float raw_v1 = (sy + sh) * inv_h;
    if (raw_u0 >= 1.0f || raw_v0 >= 1.0f || raw_u1 <= 0.0f || raw_v1 <= 0.0f) return;

    // Inset Nearest-sampled tile UVs slightly away from atlas seams so every tile on the same
    // tileset page shares identical uv_clamp = {0, 0, 1, 1} for Deko3D MvQuad batch merging.
    const float eps_u = 1e-4f * inv_w;
    const float eps_v = 1e-4f * inv_h;
    float u0 = raw_u0 + eps_u;
    float v0 = raw_v0 + eps_v;
    float u1 = raw_u1 - eps_u;
    float v1 = raw_v1 - eps_v;
    if (u0 > u1) u0 = u1 = 0.5f * (raw_u0 + raw_u1);
    if (v0 > v1) v0 = v1 = 0.5f * (raw_v0 + raw_v1);

    auto xf = [&](float lx, float ly, float& ox, float& oy) noexcept {
        ox = p.world_a * lx + p.world_c * ly + p.world_tx;
        oy = p.world_b * lx + p.world_d * ly + p.world_ty;
    };
    MvDrawCmd cmd{};
    cmd.kind = MvDrawCmdKind::Quad;
    cmd.shader = MvShaderKind::Quad;
    cmd.blend = MvBlendMode::Normal;
    cmd.sampler = MvSamplerMode::Nearest;
    cmd.surface = ts.surface;
    cmd.is_solid = false;

    xf(dx, dy, cmd.pos_xy[0], cmd.pos_xy[1]);
    xf(dx + dw, dy, cmd.pos_xy[2], cmd.pos_xy[3]);
    xf(dx + dw, dy + dh, cmd.pos_xy[4], cmd.pos_xy[5]);
    xf(dx, dy + dh, cmd.pos_xy[6], cmd.pos_xy[7]);

    cmd.uv_xy[0] = u0; cmd.uv_xy[1] = v0;
    cmd.uv_xy[2] = u1; cmd.uv_xy[3] = v0;
    cmd.uv_xy[4] = u1; cmd.uv_xy[5] = v1;
    cmd.uv_xy[6] = u0; cmd.uv_xy[7] = v1;

    cmd.uv_clamp[0] = 0.0f;
    cmd.uv_clamp[1] = 0.0f;
    cmd.uv_clamp[2] = 1.0f;
    cmd.uv_clamp[3] = 1.0f;

    const std::uint8_t a = static_cast<std::uint8_t>(std::clamp(p.world_alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
    cmd.color = rhi::Color4::rgba(255u, 255u, 255u, a);
    out.push_back(cmd);
}

void push_shadow_quad(const MvTilemap::Params& p, float dx, float dy, float dw, float dh,
                      std::vector<MvDrawCmd>& out) {
    auto xf = [&](float lx, float ly, float& ox, float& oy) noexcept {
        ox = p.world_a * lx + p.world_c * ly + p.world_tx;
        oy = p.world_b * lx + p.world_d * ly + p.world_ty;
    };
    MvDrawCmd cmd{};
    cmd.kind = MvDrawCmdKind::Quad;
    cmd.shader = MvShaderKind::Quad;
    cmd.blend = MvBlendMode::Normal;
    cmd.sampler = MvSamplerMode::Nearest;
    cmd.is_solid = true;

    xf(dx, dy, cmd.pos_xy[0], cmd.pos_xy[1]);
    xf(dx + dw, dy, cmd.pos_xy[2], cmd.pos_xy[3]);
    xf(dx + dw, dy + dh, cmd.pos_xy[4], cmd.pos_xy[5]);
    xf(dx, dy + dh, cmd.pos_xy[6], cmd.pos_xy[7]);

    const float alpha = std::clamp(p.world_alpha, 0.0f, 1.0f) * 0.5f;
    cmd.color = rhi::Color4::rgba(0u, 0u, 0u, static_cast<std::uint8_t>(alpha * 255.0f + 0.5f));
    out.push_back(cmd);
}

void emit_normal_tile(const MvTilemap::Params& p, int tile_id, float dx, float dy,
                      std::vector<MvDrawCmd>& out) {
    const int set_number = MvTilemap::is_tile_a5(tile_id) ? 4 : (5 + tile_id / 256);
    const float w = static_cast<float>(p.tile_width);
    const float h = static_cast<float>(p.tile_height);
    const float sx = static_cast<float>(((tile_id / 128) % 2 * 8) + (tile_id % 8)) * w;
    const float sy = static_cast<float>(((tile_id % 256) / 8) % 16) * h;
    push_quad(p, set_number, sx, sy, w, h, dx, dy, w, h, out);
}

void emit_autotile(const MvTilemap::Params& p, int tile_id, float dx, float dy,
                   std::vector<MvDrawCmd>& out) {
    const int kind = MvTilemap::autotile_kind(tile_id);
    const int shape = MvTilemap::autotile_shape(tile_id);
    const int tx = kind % 8;
    const int ty = kind / 8;
    int bx = 0;
    int by = 0;
    int set_number = 0;
    bool is_table = false;
    enum class TableKind { Floor, Wall, Waterfall };
    TableKind tk = TableKind::Floor;

    if (MvTilemap::is_tile_a1(tile_id)) {
        static constexpr int kWaterSeq[4] = {0, 1, 2, 1};
        const int water_idx = kWaterSeq[pos_mod(p.animation_frame, 4)];
        set_number = 0;
        if (kind == 0) {
            bx = water_idx * 2;
            by = 0;
        } else if (kind == 1) {
            bx = water_idx * 2;
            by = 3;
        } else if (kind == 2) {
            bx = 6;
            by = 0;
        } else if (kind == 3) {
            bx = 6;
            by = 3;
        } else {
            bx = (tx / 4) * 8;
            by = ty * 6 + ((tx / 2) % 2) * 3;
            if (kind % 2 == 0) {
                bx += water_idx * 2;
            } else {
                bx += 6;
                tk = TableKind::Waterfall;
                by += pos_mod(p.animation_frame, 3);
            }
        }
    } else if (MvTilemap::is_tile_a2(tile_id)) {
        set_number = 1;
        bx = tx * 2;
        by = (ty - 2) * 3;
        is_table = is_table_tile(p, tile_id);
    } else if (MvTilemap::is_tile_a3(tile_id)) {
        set_number = 2;
        bx = tx * 2;
        by = (ty - 6) * 2;
        tk = TableKind::Wall;
    } else if (MvTilemap::is_tile_a4(tile_id)) {
        set_number = 3;
        bx = tx * 2;
        by = ((ty - 10) * 5 + ((ty % 2 == 1) ? 1 : 0)) / 2;
        if (ty % 2 == 1) tk = TableKind::Wall;
    }

    const int (*quads)[2] = nullptr;
    if (tk == TableKind::Floor) {
        if (shape >= 0 && shape < 48) quads = kFloorAutotileTable[shape];
    } else if (tk == TableKind::Wall) {
        if (shape >= 0 && shape < 16) quads = kWallAutotileTable[shape];
    } else {
        if (shape >= 0 && shape < 4) quads = kWaterfallAutotileTable[shape];
    }
    if (!quads) return;

    const float w1 = static_cast<float>(p.tile_width) * 0.5f;
    const float h1 = static_cast<float>(p.tile_height) * 0.5f;
    static constexpr int kTableFlip[4] = {0, 3, 2, 1};
    for (int i = 0; i < 4; ++i) {
        const int qsx = quads[i][0];
        const int qsy = quads[i][1];
        const float sx1 = static_cast<float>(bx * 2 + qsx) * w1;
        const float sy1 = static_cast<float>(by * 2 + qsy) * h1;
        const float dx1 = dx + static_cast<float>(i % 2) * w1;
        float dy1 = dy + static_cast<float>(i / 2) * h1;
        if (is_table && (qsy == 1 || qsy == 5)) {
            const int qsx2 = (qsy == 1 && qsx >= 0 && qsx < 4) ? kTableFlip[qsx] : qsx;
            const float sx2 = static_cast<float>(bx * 2 + qsx2) * w1;
            const float sy2 = static_cast<float>(by * 2 + 3) * h1;
            push_quad(p, set_number, sx2, sy2, w1, h1, dx1, dy1, w1, h1, out);
            dy1 += h1 * 0.5f;
            push_quad(p, set_number, sx1, sy1, w1, h1 * 0.5f, dx1, dy1, w1, h1 * 0.5f, out);
        } else {
            push_quad(p, set_number, sx1, sy1, w1, h1, dx1, dy1, w1, h1, out);
        }
    }
}

void emit_tile(const MvTilemap::Params& p, int tile_id, float dx, float dy,
               std::vector<MvDrawCmd>& out) {
    if (!MvTilemap::is_visible_tile(tile_id)) return;
    if (MvTilemap::is_autotile(tile_id)) {
        emit_autotile(p, tile_id, dx, dy, out);
    } else {
        emit_normal_tile(p, tile_id, dx, dy, out);
    }
}

void emit_table_edge(const MvTilemap::Params& p, int tile_id, float dx, float dy,
                     std::vector<MvDrawCmd>& out) {
    if (!MvTilemap::is_tile_a2(tile_id)) return;
    const int kind = MvTilemap::autotile_kind(tile_id);
    const int shape = MvTilemap::autotile_shape(tile_id);
    if (shape < 0 || shape >= 48) return;
    const int bx = (kind % 8) * 2;
    const int by = (kind / 8 - 2) * 3;
    const float w1 = static_cast<float>(p.tile_width) * 0.5f;
    const float h1 = static_cast<float>(p.tile_height) * 0.5f;
    for (int i = 0; i < 2; ++i) {
        const int qsx = kFloorAutotileTable[shape][2 + i][0];
        const int qsy = kFloorAutotileTable[shape][2 + i][1];
        const float sx1 = static_cast<float>(bx * 2 + qsx) * w1;
        const float sy1 = static_cast<float>(by * 2 + qsy) * h1 + h1 * 0.5f;
        const float dx1 = dx + static_cast<float>(i % 2) * w1;
        const float dy1 = dy + static_cast<float>(i / 2) * h1;
        push_quad(p, 1, sx1, sy1, w1, h1 * 0.5f, dx1, dy1, w1, h1 * 0.5f, out);
    }
}

void emit_shadow(const MvTilemap::Params& p, int shadow_bits, float dx, float dy,
                 std::vector<MvDrawCmd>& out) {
    if ((shadow_bits & 0x0F) == 0) return;
    const float w1 = static_cast<float>(p.tile_width) * 0.5f;
    const float h1 = static_cast<float>(p.tile_height) * 0.5f;
    for (int i = 0; i < 4; ++i) {
        if ((shadow_bits & (1 << i)) != 0) {
            push_shadow_quad(p, dx + static_cast<float>(i % 2) * w1,
                             dy + static_cast<float>(i / 2) * h1, w1, h1, out);
        }
    }
}

} // namespace

void MvTilemap::emit_layer(const Params& p, bool upper_layer, std::vector<MvDrawCmd>& out_cmds) {
    if (p.tile_width <= 0 || p.tile_height <= 0 || p.map_width <= 0 || p.map_height <= 0 ||
        p.map_data.empty() || p.world_alpha <= 0.0f) {
        return;
    }

    const int ox = static_cast<int>(std::floor(p.origin_x));
    const int oy = static_cast<int>(std::floor(p.origin_y));
    const int start_x = static_cast<int>(std::floor(static_cast<double>(ox) / p.tile_width));
    const int start_y = static_cast<int>(std::floor(static_cast<double>(oy) / p.tile_height));
    const int cols = (p.view_width + p.tile_width - 1) / p.tile_width + 2;
    const int rows = (p.view_height + p.tile_height - 1) / p.tile_height + 2;

    for (int y = -1; y < rows; ++y) {
        const int my = start_y + y;
        const float screen_y = static_cast<float>(my * p.tile_height - oy);
        for (int x = -1; x < cols; ++x) {
            const int mx = start_x + x;
            const float screen_x = static_cast<float>(mx * p.tile_width - ox);

            const int t0 = read_map_data(p, mx, my, 0);
            const int t1 = read_map_data(p, mx, my, 1);
            const int t2 = read_map_data(p, mx, my, 2);
            const int t3 = read_map_data(p, mx, my, 3);
            const int shadow_bits = read_map_data(p, mx, my, 4);
            const int upper_t1 = read_map_data(p, mx, my - 1, 1);

            if (!upper_layer) {
                if (t0 && !is_higher_tile(p, t0)) emit_tile(p, t0, screen_x, screen_y, out_cmds);
                if (t1 && !is_higher_tile(p, t1)) emit_tile(p, t1, screen_x, screen_y, out_cmds);
                if (shadow_bits & 0x0F) emit_shadow(p, shadow_bits, screen_x, screen_y, out_cmds);
                if (is_table_tile(p, upper_t1) && !is_table_tile(p, t1) && !is_shadowing_tile(t0)) {
                    emit_table_edge(p, upper_t1, screen_x, screen_y, out_cmds);
                }
                if (t2 && !is_higher_tile(p, t2)) emit_tile(p, t2, screen_x, screen_y, out_cmds);
                if (t3 && !is_higher_tile(p, t3)) emit_tile(p, t3, screen_x, screen_y, out_cmds);
            } else {
                if (t0 && is_higher_tile(p, t0)) emit_tile(p, t0, screen_x, screen_y, out_cmds);
                if (t1 && is_higher_tile(p, t1)) emit_tile(p, t1, screen_x, screen_y, out_cmds);
                if (t2 && is_higher_tile(p, t2)) emit_tile(p, t2, screen_x, screen_y, out_cmds);
                if (t3 && is_higher_tile(p, t3)) emit_tile(p, t3, screen_x, screen_y, out_cmds);
            }
        }
    }
}

} // namespace winter::mv
